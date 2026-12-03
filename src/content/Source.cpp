#include "content/Source.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <system_error>

namespace ots::content {

namespace fs = std::filesystem;

bool isPackagePath(std::string_view path) {
    if (path.empty() || path.size() > 1024 || path.front() == '/' || path.back() == '/') return false;
    if (path.find('\\') != std::string_view::npos || path.find('\0') != std::string_view::npos || path.find(':') != std::string_view::npos) return false;
    for (std::size_t start = 0;;) {
        const std::size_t slash = path.find('/', start);
        const std::string_view part = path.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return true;
}

DirSource::DirSource(fs::path root) : root_(std::move(root)) {
    std::error_code ec;
    base_ = fs::weakly_canonical(root_, ec);
    if (ec) base_.clear();
}

Expected<std::vector<std::string>> DirSource::list() const {
    std::error_code ec;
    const fs::path& base = base_;
    if (base.empty() || !fs::is_directory(base, ec)) return Unexpected(std::format("{}: not a directory", root_.string()));
    std::vector<std::string> out;
    // symbolic links are listed but not followed into directories
    for (auto it = fs::recursive_directory_iterator(base, fs::directory_options::none, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::string rel = fs::relative(it->path(), base, ec).generic_string();
        if (ec) break;
        if (isPackagePath(rel)) out.push_back(std::move(rel));
    }
    if (ec) return Unexpected(std::format("{}: {}", root_.string(), ec.message()));
    std::ranges::sort(out);
    return out;
}

Expected<std::string> DirSource::read(std::string_view path) const {
    if (!isPackagePath(path)) return Unexpected(std::format("{}: '{}' is not a package path", root_.string(), path));
    std::error_code ec;
    const fs::path& base = base_;
    if (base.empty()) return Unexpected(std::format("{}: not a directory", root_.string()));
    const fs::path file = fs::weakly_canonical(base / fs::path(std::string(path)), ec);
    if (ec) return Unexpected(std::format("{}: {}: {}", root_.string(), path, ec.message()));
    // the resolved file must stay inside the package (a symbolic link may point anywhere)
    const auto [b, f] = std::ranges::mismatch(base, file);
    if (b != base.end()) return Unexpected(std::format("{}: '{}' leads outside the package", root_.string(), path));
    std::ifstream in(file, std::ios::binary);
    if (!in) return Unexpected(std::format("{}: cannot read '{}'", root_.string(), path));
    return std::string(std::istreambuf_iterator<char>(in), {});
}

} // namespace ots::content
