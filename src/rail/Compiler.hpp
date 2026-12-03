#pragma once
// rail::Compiler (docs/railway-world-architecture-spec.md §5.2, §5.4, §6.1, §7.2, §7.3): content
// packages → one RailSnapshot.
//
//  1. Detail directories: facilities/<dir>/facility.json and sections/<dir>/section.json name a
//     resource; the package provides it (owner), implements it (an alternative implementation,
//     §5.4) or extends it (adds components). The other files of the directory are its
//     components (ports, topology, geometry, signals, blocks, interlocking, platforms,
//     attributes, references .json).
//  2. Selection: an implementation is a directory with a topology. One: chosen. More: the world
//     settings must select one (no silent priority), and all must keep one boundary-port name
//     set. One component from two packages is an error.
//  3. Each part's local names (e001, n1, w1 …) resolve within it; its geometry (map plane of
//     its frame, see PartFrame) gives every edge its alignment and length.
//  4. Boundary ports join by name only (connections.json of any package), checked as §7.3
//     (5 cm apart horizontally and vertically, facing tangents within 0.1°, a common gauge,
//     matching allowed directions; other electrification / signalling: a warning).
//  5. Transitions: as written, from switch shorthands (toe / normal / reverse), and through a
//     node of exactly two edge ends that has none written. Then Topology::build() checks that
//     every switch state combination leaves at most one way out of a port.
//  6. Signals, platforms, blocks, interlocking routes (their switches derived from the path) and
//     linear referencing (references.json → lines.json references) on the compiled edges.
//
// Deterministic: parts are compiled in address order, packages in load order; nothing depends
// on file system or hash map order.
#include "content/Macro.hpp"
#include "content/PackageSet.hpp"
#include "rail/RailSnapshot.hpp"

#include <map>
#include <optional>

namespace ots::rail {

struct CompileOptions {
    std::map<Address, Address> select; // resource → implementing package
    std::vector<Address> scenarios;    // accepted, merged later (spec: scenario compile deferred)
};

struct CompileResult {
    std::optional<RailSnapshot> snapshot; // none when there were errors
    content::Report report;
};

[[nodiscard]] CompileResult compile(const content::PackageSet& packages, const content::MacroNetwork& macro, const CompileOptions& options = {});

// Boundary-port tolerances (§7.3)
inline constexpr double kPortDistanceM = 0.05, kPortHeightM = 0.05, kPortAngleDeg = 0.1;

} // namespace ots::rail
