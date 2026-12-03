#include "content/Zip.hpp"

#include <miniz.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <set>

namespace ots::content {

using phx::u32;
using phx::u64;

struct ZipSource::Archive {
    mz_zip_archive zip{};
};

ZipSource::~ZipSource() {
    if (zip_) mz_zip_reader_end(&zip_->zip);
}

Expected<std::unique_ptr<ZipSource>> ZipSource::open(const std::filesystem::path& file, const ZipLimits& limits) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return Unexpected(std::format("{}: cannot read", file.string()));
    std::string bytes((std::istreambuf_iterator<char>(in)), {});
    return fromBytes(std::move(bytes), file.string(), limits);
}

Expected<std::unique_ptr<ZipSource>> ZipSource::fromBytes(std::string bytes, std::string name, const ZipLimits& limits) {
    std::unique_ptr<ZipSource> s(new ZipSource());
    s->bytes_ = std::move(bytes), s->name_ = std::move(name), s->limits_ = limits;
    s->zip_ = std::make_unique<Archive>();
    auto bad = [&](std::string why) { return Unexpected(std::format("{}: {}", s->name_, why)); };
    if (!mz_zip_reader_init_mem(&s->zip_->zip, s->bytes_.data(), s->bytes_.size(), 0)) {
        s->zip_.reset();
        return bad("not a ZIP archive");
    }
    mz_zip_archive& z = s->zip_->zip;
    const u32 n = mz_zip_reader_get_num_files(&z);
    if (n > limits.entries) return bad(std::format("{} entries (at most {})", n, limits.entries));
    std::set<std::string> folded;
    u64 total = 0;
    for (u32 i = 0; i < n; ++i) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&z, i, &st)) return bad(std::format("entry {} unreadable", i));
        std::string path = st.m_filename;
        if (st.m_is_directory) {
            if (!path.empty() && path.back() == '/') path.pop_back();
            if (!path.empty() && !isPackagePath(path)) return bad(std::format("directory '{}' is not a package path", st.m_filename));
            continue;
        }
        if (!isPackagePath(path)) return bad(std::format("'{}' is not a package path (absolute, '..', backslash or drive)", path));
        std::string lower = path;
        std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (!folded.insert(lower).second) return bad(std::format("'{}' twice (names may differ only in case on some file systems)", path));
        if (st.m_is_encrypted) return bad(std::format("'{}' is encrypted", path));
        if (!st.m_is_supported || (st.m_method != 0 && st.m_method != MZ_DEFLATED)) return bad(std::format("'{}': compression method {} (stored or deflate only)", path, st.m_method));
        if ((st.m_version_made_by >> 8) == 3 && ((st.m_external_attr >> 16) & 0170000) == 0120000) return bad(std::format("'{}' is a symbolic link", path));
        if (st.m_uncomp_size > limits.entryBytes) return bad(std::format("'{}': {} bytes inflated (at most {})", path, st.m_uncomp_size, limits.entryBytes));
        if (st.m_uncomp_size > limits.ratioFloor && double(st.m_uncomp_size) > limits.ratio * double(std::max<u64>(st.m_comp_size, 1)))
            return bad(std::format("'{}': compressed {}:1 (at most {}:1)", path, u64(double(st.m_uncomp_size) / double(std::max<u64>(st.m_comp_size, 1))), limits.ratio));
        total += st.m_uncomp_size;
        if (total > limits.totalBytes) return bad(std::format("more than {} bytes inflated in all", limits.totalBytes));
        s->files_.emplace(std::move(path), Entry{i, u64(st.m_uncomp_size), st.m_crc32});
    }
    return s;
}

Expected<std::vector<std::string>> ZipSource::list() const {
    std::vector<std::string> out;
    for (const auto& [path, entry] : files_) out.push_back(path);
    return out; // std::map order: byte order
}

Expected<std::string> ZipSource::read(std::string_view path) const {
    const auto it = files_.find(path);
    if (it == files_.end()) return Unexpected(std::format("{}: no '{}'", name_, path));
    const auto [index, declared, crc] = it->second;
    mz_zip_reader_extract_iter_state* iter = mz_zip_reader_extract_iter_new(&zip_->zip, index, 0);
    if (!iter) return Unexpected(std::format("{}: '{}' cannot be read", name_, path));
    // inflate in pieces, never past the size the archive declared (or the limits)
    std::string out;
    char buf[1 << 16];
    bool overflow = false;
    for (;;) {
        const std::size_t got = mz_zip_reader_extract_iter_read(iter, buf, sizeof buf);
        if (got == 0) break;
        if (out.size() + got > declared) {
            overflow = true;
            break;
        }
        out.append(buf, got);
    }
    const bool ok = mz_zip_reader_extract_iter_free(iter);
    if (overflow) return Unexpected(std::format("{}: '{}' inflates to more than it declares", name_, path));
    // the CRC once more over exactly the bytes handed out (miniz checks it too; this does not
    // depend on how a miniz version treats stored entries or partial reads)
    const bool crcOk = mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(out.data()), out.size()) == crc;
    if (!ok || out.size() != declared || !crcOk) return Unexpected(std::format("{}: '{}' is damaged (size or CRC)", name_, path));
    return out;
}

Expected<std::string> makeZip(const std::vector<std::pair<std::string, std::string>>& files) {
    std::vector<std::pair<std::string, std::string>> sorted = files;
    std::ranges::sort(sorted, {}, &std::pair<std::string, std::string>::first);
    mz_zip_archive z{};
    if (!mz_zip_writer_init_heap(&z, 0, 0)) return Unexpected(std::string("zip: cannot start an archive"));
    MZ_TIME_T fixed = 315532800; // 1980-01-01, the earliest DOS time: no build time in the archive
    for (const auto& [path, data] : sorted) {
        if (!isPackagePath(path)) {
            mz_zip_writer_end(&z);
            return Unexpected(std::format("zip: '{}' is not a package path", path));
        }
        if (!mz_zip_writer_add_mem_ex_v2(&z, path.c_str(), data.data(), data.size(), nullptr, 0, MZ_DEFAULT_LEVEL, 0, 0, &fixed, nullptr, 0, nullptr, 0)) {
            mz_zip_writer_end(&z);
            return Unexpected(std::format("zip: cannot add '{}'", path));
        }
    }
    void* buf = nullptr;
    std::size_t size = 0;
    if (!mz_zip_writer_finalize_heap_archive(&z, &buf, &size)) {
        mz_zip_writer_end(&z);
        return Unexpected(std::string("zip: cannot finish the archive"));
    }
    std::string out(static_cast<const char*>(buf), size);
    mz_free(buf); // the finished archive is the caller's
    mz_zip_writer_end(&z);
    return out;
}

Expected<std::string> packSource(const Source& source) {
    const auto files = source.list();
    if (!files) return Unexpected(files.error());
    std::vector<std::pair<std::string, std::string>> content;
    for (const std::string& f : *files) {
        auto data = source.read(f);
        if (!data) return Unexpected(data.error());
        content.emplace_back(f, std::move(*data));
    }
    return makeZip(content);
}

} // namespace ots::content
