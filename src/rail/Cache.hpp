#pragma once
// The compiled-world cache, .otscache (docs/railway-world-architecture-spec.md §6.2–§6.4).
//
//   Header  { char magic[8] = "OTSCACHE"; u32 version; u32 endianTag = 0x01020304;
//             u64 compilerHash; u64 infraHash; u32 sectionCount; u32 reserved; }
//   Section { u32 kind; u32 align; u64 offset; u64 size; u64 count; }[sectionCount]
//   Data    64-byte aligned, fixed-width little-endian integers and IEEE doubles, no pointers,
//           strings as one blob + a u32 offset table
//
// Reading checks every offset, size, count and index and rebuilds the topology through its
// builder (which checks it again); a file that fails any check is refused and recompiled. The
// same snapshot always writes the same bytes.
//
// Hashes, kept apart (§6.4): infraHash over everything that changes what trains do (topology,
// geometry, signals, attributes, LRS, the implementations chosen) — the cache key, the multiplayer
// match condition and save compatibility; localeHash over language files (display only);
// assetHash over assets/ (render caches; multiplayer: a warning).
#include "content/PackageSet.hpp"
#include "rail/Compiler.hpp"
#include "rail/RailSnapshot.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace ots::rail {

inline constexpr u32 kCacheVersion = 3;

// FNV-1a, 64 bit (stable across platforms and runs; not for security).
[[nodiscard]] u64 fnv1a(std::string_view bytes, u64 h = 0xcbf29ce484222325ull);
[[nodiscard]] u64 compilerHash();

[[nodiscard]] std::string writeCache(const RailSnapshot& s);
[[nodiscard]] Expected<RailSnapshot> readCache(std::string_view bytes);
// The cache file opened for running a world (spec §6.1): checked whole like readCache, but only
// the skeleton (everything except the alignments' elements) is kept; each part's elements are
// read from the file when first needed, at most `budget` parts at once
// (RailSnapshot::GeometryLoader).
[[nodiscard]] Expected<RailSnapshot> openCacheLazy(const std::filesystem::path& file, std::size_t budget = 64);
[[nodiscard]] u64 infraHash(const RailSnapshot& s);

[[nodiscard]] u64 localeHash(const content::PackageSet& set);
[[nodiscard]] u64 assetHash(const content::PackageSet& set);
// What the compiled result depends on: every package's files except lang/ and assets/, the
// selections and scenarios, the compiler. Names the cache file.
[[nodiscard]] u64 inputHash(const content::PackageSet& set, const CompileOptions& options);

// The cached snapshot for these inputs (<dir>/<inputHash>.otscache), or compiles and writes it
// (to a temporary file, then renamed). The compile's warnings are kept beside it
// (<inputHash>.warnings.txt) and reported again on a hit. `fromCache` tells which happened.
CompileResult compileCached(const content::PackageSet& set, const content::MacroNetwork& macro, const CompileOptions& options,
                            const std::filesystem::path& dir, bool* fromCache = nullptr);

// compileCached, then the cache file opened lazily (openCacheLazy); a fresh compile comes back whole.
CompileResult compileCachedLazy(const content::PackageSet& set, const content::MacroNetwork& macro, const CompileOptions& options,
                                const std::filesystem::path& dir, std::size_t budget = 64);

[[nodiscard]] std::string hex64(u64 v);

} // namespace ots::rail
