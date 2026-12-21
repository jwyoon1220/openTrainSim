#pragma once
// Where a content package's files come from (docs/railway-world-architecture-spec.md §5.6): a
// directory while authoring, later a .otspkg (ZIP) archive or built-in content. Two operations,
// used while compiling content, never during a simulation step.
//
// Paths are package-relative with '/' separators: no absolute paths, no '.' or '..' parts, no
// backslashes or NUL; a directory source also refuses anything that resolves outside its root
// (a symbolic link out of the package).
#include "util/Expected.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ots::content {

class Source {
public:
    virtual ~Source() = default;
    // Every file, sorted (byte order), package-relative.
    [[nodiscard]] virtual Expected<std::vector<std::string>> list() const = 0;
    [[nodiscard]] virtual Expected<std::string> read(std::string_view path) const = 0;
    // For messages: the directory or archive.
    [[nodiscard]] virtual std::string describe() const = 0;
    // A directory package: where it is (its files are read from there as they are); else none.
    [[nodiscard]] virtual std::optional<std::filesystem::path> directory() const { return std::nullopt; }
};

// A package-relative path is well formed (see above).
[[nodiscard]] bool isPackagePath(std::string_view path);

class DirSource final : public Source {
public:
    explicit DirSource(std::filesystem::path root);
    [[nodiscard]] Expected<std::vector<std::string>> list() const override;
    [[nodiscard]] Expected<std::string> read(std::string_view path) const override;
    [[nodiscard]] std::string describe() const override { return root_.string(); }
    [[nodiscard]] std::optional<std::filesystem::path> directory() const override { return root_; }

private:
    std::filesystem::path root_;
    std::filesystem::path base_; // root_ resolved once (symbolic links, ..), for the containment check
};

} // namespace ots::content
