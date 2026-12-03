#include "game/Catalogue.hpp"

#include "route/NativeRoute.hpp"
#include "route/WorldRoute.hpp"
#include "util/JSON.hpp"
#include "util/Config.hpp"
#include "util/Platform.hpp"
#include "util/Text.hpp"

#include <algorithm>
#include <fstream>
#include <set>

namespace ots {

namespace fs = std::filesystem;

std::vector<fs::path> dataRoots(const Config& cfg) {
    std::vector<fs::path> out;
    std::set<fs::path> seen;
    auto add = [&](const fs::path& p) {
        std::error_code ec;
        if (p.empty() || !fs::is_directory(p, ec)) return;
        const fs::path c = fs::weakly_canonical(p, ec);
        if (seen.insert(c).second) out.push_back(c);
    };
    if (const std::string d = cfg.get("content", "dataDir"); !d.empty()) add(fs::path(d));
    add(executableDir() / "data");
    add(executableDir() / ".." / "data");
    add(fs::current_path() / "data");
    // the routes and trains that come with openTrainSim (native routes, the test train)
    add(executableDir() / "examples");
    add(executableDir() / ".." / "examples");
    add(fs::current_path() / "examples");
    return out;
}

namespace {

std::string readHead(const fs::path& file, std::size_t limit) {
    std::ifstream f(file, std::ios::binary);
    std::string s(limit, '\0');
    f.read(s.data(), std::streamsize(limit));
    s.resize(std::size_t(f.gcount()));
    if (s.size() == limit)
        if (const auto nl = s.rfind('\n'); nl != std::string::npos) s.resize(nl); // no half characters
    if (s.starts_with("\xEF\xBB\xBF")) s.erase(0, 3);
    return isValidUtf8(s) ? s : toUtf8(s, "CP949");
}

fs::path findFileCaseless(const fs::path& dir, std::string_view name) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.is_regular_file(ec) && iequals(e.path().filename().string(), name)) return e.path();
    return {};
}

std::string cleanLine(std::string_view s) {
    s = trim(s);
    while (!s.empty() && (s.front() == '-' || s.front() == '*' || s.front() == '=')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == '-' || s.back() == '*' || s.back() == '=')) s.remove_suffix(1);
    return std::string(trim(s));
}

} // namespace

bool readRouteHeader(const fs::path& file, RouteEntry& out) {
    out.file = file;
    out.name = file.stem().string();
    if (isWorldFile(file)) { // a compiled world: listed when it has something to run
        const auto j = JSON::parseFile(file);
        if (!j || !(*j)["drive"].isObject()) return false;
        out.native = out.world = true;
        if (iendsWith(out.name, ".world")) out.name.resize(out.name.size() - 6);
        out.comment = (*j)["drive"].str("name");
        return true;
    }
    if (isNativeRoute(file)) {
        out.native = true;
        if (iendsWith(out.name, ".route")) out.name.resize(out.name.size() - 6);
        // its "name" (near the top) is the description
        const std::string head = readHead(file, 16 * 1024);
        if (const auto k = head.find("\"name\""); k != std::string::npos)
            if (const auto a = head.find('"', head.find(':', k) + 1); a != std::string::npos)
                if (const auto b = head.find('"', a + 1); b != std::string::npos) out.comment = head.substr(a + 1, b - a - 1);
        return true;
    }
    const std::string text = readHead(file, 256 * 1024);
    std::string ctx;
    bool route = false, mesh = false;
    for (const std::string& raw : splitLines(text)) {
        std::string_view line = trim(raw);
        if (const auto c = line.find(';'); c != std::string_view::npos) line = trim(line.substr(0, c));
        if (line.empty()) continue;
        const std::string l = lower(line.substr(0, std::min<std::size_t>(line.size(), 32)));
        if (l.starts_with("createmeshbuilder") || l.starts_with("[meshbuilder]") || l.starts_with("addvertex")) mesh = true;
        if (l.starts_with("with ")) {
            ctx = std::string(trim(std::string_view(l).substr(5)));
            if (ctx == "route" || ctx == "track" || ctx == "train" || ctx == "structure") route = true;
            continue;
        }
        // command and argument: "Route.Comment text", ".Comment text", "Route.Comment(text)"
        const std::size_t cut = line.find_first_of(" \t(");
        std::string cmd = lower(line.substr(0, cut));
        std::string_view arg = cut == std::string_view::npos ? std::string_view() : trim(line.substr(cut));
        if (arg.starts_with('(')) {
            arg.remove_prefix(1);
            if (arg.ends_with(')')) arg.remove_suffix(1);
            arg = trim(arg);
        }
        if (cmd.starts_with('.')) cmd = ctx + cmd;
        if (cmd.starts_with("route.") || cmd.starts_with("track.") || cmd.starts_with("train.") || cmd.starts_with("options.")) route = true;
        if (cmd == "route.comment" && out.comment.empty()) out.comment = std::string(arg);
        else if (cmd == "route.image" && out.image.empty() && !arg.empty()) {
            fs::path img = file.parent_path() / fs::path(std::string(arg));
            std::error_code ec;
            if (!fs::exists(img, ec)) img = findFileCaseless(file.parent_path(), img.filename().string());
            out.image = img;
        } else if (cmd == "train.folder" && out.trainHint.empty()) out.trainHint = std::string(arg);
    }
    return route && !mesh;
}

Catalogue scanContent(const std::vector<fs::path>& roots) {
    Catalogue cat;
    cat.roots = roots;
    std::set<fs::path> trainFolders;
    for (const fs::path& root : roots) {
        std::error_code ec;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
        for (; it != end; it.increment(ec)) {
            if (ec) break;
            const fs::path& p = it->path();
            const std::string fn = p.filename().string();
            if (it->is_directory(ec)) {
                // object libraries, sounds and the voice models hold no routes or trains
                if (iequals(fn, "Object") || iequals(fn, "Sound") || iequals(fn, "voice") || iequals(fn, "sky") || it.depth() > 4)
                    it.disable_recursion_pending();
                continue;
            }
            if (iequals(fn, "train.dat")) {
                // Railway/... holds the route's AI traffic models (TFO), not trains to drive
                const bool traffic = std::ranges::any_of(fs::relative(p, root, ec), [](const fs::path& c) { return iequals(c.string(), "Railway"); });
                if (!traffic) trainFolders.insert(p.parent_path());
                continue;
            }
            const bool candidate = iendsWith(fn, ".route.json") || iendsWith(fn, ".world.json") ||
                                   ((iendsWith(fn, ".csv") || iendsWith(fn, ".rw")) && ifind(p.parent_path().string(), "route") != std::string::npos);
            if (!candidate) continue;
            if (RouteEntry r; readRouteHeader(p, r)) cat.routes.push_back(std::move(r));
        }
    }
    for (const fs::path& folder : trainFolders) {
        TrainEntry t;
        t.folder = folder;
        t.name = folder.filename().string();
        if (const fs::path txt = findFileCaseless(folder, "train.txt"); !txt.empty())
            for (const std::string& line : splitLines(readHead(txt, 8192)))
                if (std::string c = cleanLine(line); !c.empty()) {
                    t.description = std::move(c);
                    break;
                }
        t.image = findFileCaseless(folder, "train.png");
        if (t.image.empty()) t.image = findFileCaseless(folder, "train.jpg");
        cat.trains.push_back(std::move(t));
    }
    std::ranges::sort(cat.routes, {}, &RouteEntry::name);
    std::ranges::sort(cat.trains, {}, &TrainEntry::name);
    return cat;
}

} // namespace ots
