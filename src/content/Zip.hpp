#pragma once
// .otspkg content packages: the package directory as a ZIP archive (docs/railway-world-architecture-spec.md
// §5.5, §7.3), read with miniz (the copy tinyexr bundles). Read while compiling content only.
//
// Opening checks every entry before anything is read: a package path (no absolute paths, '..',
// backslashes, drive letters), no two names equal ignoring case, no encryption, stored or
// deflate only, no symbolic links, and the limits below on the sizes the archive declares.
// Reading checks the bytes actually inflated against the entry's declared size and its CRC (so
// the total stays within the limit however often a file is read).
#include "content/Source.hpp"
#include "phx/core/Types.hpp"

#include <map>
#include <memory>
#include <utility>

namespace ots::content {

struct ZipLimits {
    phx::u64 entryBytes = phx::u64(512) << 20;  // one file inflated
    phx::u64 totalBytes = phx::u64(4) << 30;    // all files inflated (declared); a read never passes its entry's declared size
    phx::u32 entries = 65535;
    double ratio = 200.0;                       // inflated : compressed, for files over ratioFloor
    phx::u64 ratioFloor = phx::u64(1) << 20;
};

class ZipSource final : public Source {
public:
    static Expected<std::unique_ptr<ZipSource>> open(const std::filesystem::path& file, const ZipLimits& limits = {});
    static Expected<std::unique_ptr<ZipSource>> fromBytes(std::string bytes, std::string name, const ZipLimits& limits = {});
    ~ZipSource() override;
    [[nodiscard]] Expected<std::vector<std::string>> list() const override;
    [[nodiscard]] Expected<std::string> read(std::string_view path) const override;
    [[nodiscard]] std::string describe() const override { return name_; }

private:
    ZipSource() = default;
    struct Archive;
    std::unique_ptr<Archive> zip_;
    std::string bytes_, name_;
    ZipLimits limits_;
    struct Entry {
        phx::u32 index;
        phx::u64 size; // declared, inflated
        phx::u32 crc;
    };
    std::map<std::string, Entry, std::less<>> files_;
};

// A ZIP archive of the given files (package path → bytes), deflated, with fixed timestamps and in
// path order: the same files always give the same bytes.
Expected<std::string> makeZip(const std::vector<std::pair<std::string, std::string>>& files);

// A source's files as a ZIP archive (an authoring directory → its .otspkg).
Expected<std::string> packSource(const Source& source);

} // namespace ots::content
