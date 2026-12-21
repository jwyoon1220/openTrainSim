// ots_world_editor: a browser editor for a compiled world's facilities and sections
// (docs/world-editor.md): the track layout of a station (edges, turnouts with their grade),
// platforms (dragged by hand, screen doors on / off), signals, neutral sections, route objects and
// the blocks the signals make.
//
//   ots_world_editor <world.json> [--port 8091] [--bind 127.0.0.1]
//
// The page edits a part's JSON files (topology, geometry, signals, signs, platforms, blocks,
// objects, attributes, ports, interlocking, references) itself; the server
//  * lists the world's parts (facilities and sections of its directory packages),
//  * hands a part's files and the package's models (assets/),
//  * previews: compiles the whole world with the page's files in place of the part's (the game's
//    own compiler: what it shows is what the game will load) and returns the part's edges as
//    lines (every 2 m: plane east / north, distance along the rail and along the plan), the
//    blocks, and the compiler's errors and warnings,
//  * saves: the files as they are, the old ones kept as .bak.
// Requests from other pages are refused (the X-OTS-Editor header).
#include "content/PackageSet.hpp"
#include "net/HTTPServer.hpp"
#include "phx/core/Log.hpp"
#include "rail/Compiler.hpp"
#include "rail/MacroRouting.hpp"
#include "util/JSON.hpp"
#include "util/Text.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace ots;
using phx::u32;
using rail::EdgeHandle;
namespace fs = std::filesystem;

namespace {

extern const char* const kPage;
volatile std::sig_atomic_t gStop = 0;

std::string q(std::string_view s) {
    std::string o = "\"";
    for (const char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) o += std::format("\\u{:04x}", int(c));
            else o += c;
        }
    }
    return o + "\"";
}
std::string n(double v, int digits = 2) { return std::isfinite(v) ? std::format("{:.{}f}", v, digits) : "null"; }

// The part's component files the page edits.
constexpr const char* kFiles[] = {"topology.json", "geometry.json", "signals.json", "signs.json", "platforms.json", "blocks.json",
                                  "objects.json",  "attributes.json", "ports.json", "interlocking.json", "references.json"};

// A package directory with some of its files replaced (the page's, not yet saved).
class OverlaySource final : public content::Source {
public:
    OverlaySource(std::unique_ptr<content::Source> base, std::map<std::string, std::string> files) : base_(std::move(base)), files_(std::move(files)) {}
    [[nodiscard]] Expected<std::vector<std::string>> list() const override {
        auto l = base_->list();
        if (!l) return l;
        std::set<std::string> all(l->begin(), l->end());
        for (const auto& [p, t] : files_)
            if (!t.empty()) all.insert(p);
        for (const auto& [p, t] : files_)
            if (t.empty()) all.erase(p); // (removed)
        return std::vector<std::string>(all.begin(), all.end());
    }
    [[nodiscard]] Expected<std::string> read(std::string_view path) const override {
        if (const auto it = files_.find(std::string(path)); it != files_.end()) return it->second;
        return base_->read(path);
    }
    [[nodiscard]] std::string describe() const override { return base_->describe() + " (edited)"; }
    [[nodiscard]] std::optional<fs::path> directory() const override { return base_->directory(); }

private:
    std::unique_ptr<content::Source> base_;
    std::map<std::string, std::string> files_;
};

struct PartInfo {
    std::string id;        // its address
    fs::path package, dir; // the package directory, the part's directory
    std::string rel;       // the part's directory relative to the package ("facilities/sema")
    bool section = false;
};

struct World {
    fs::path file;
    content::WorldConfig config;
    std::vector<PartInfo> parts;
};

std::vector<PartInfo> findParts(const content::WorldConfig& cfg) {
    std::vector<PartInfo> out;
    for (const fs::path& pkg : cfg.packages) {
        if (!fs::is_directory(pkg)) continue;
        for (const char* kind : {"facilities", "sections"}) {
            std::error_code ec;
            for (const auto& d : fs::directory_iterator(pkg / kind, ec)) {
                const bool section = std::string_view(kind) == "sections";
                const auto j = JSON::parseFile(d.path() / (section ? "section.json" : "facility.json"));
                if (!j || j->str("id").empty()) continue;
                out.push_back({j->str("id"), pkg, d.path(), std::string(kind) + "/" + d.path().filename().string(), section});
            }
        }
    }
    std::ranges::sort(out, {}, &PartInfo::id);
    return out;
}

const PartInfo* findPart(const World& w, std::string_view id) {
    for (const PartInfo& p : w.parts)
        if (p.id == id) return &p;
    return nullptr;
}

// {"files": {"topology.json": "…", …}, "assets": [ … ]}
std::string partFiles(const PartInfo& p) {
    std::string files;
    for (const char* f : kFiles) {
        const auto t = readTextFile(p.dir / f);
        files += std::format("{}{}:{}", files.empty() ? "" : ",", q(f), q(t.value_or("")));
    }
    std::string assets;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(p.package / "assets", ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::string ext = it->path().extension().string();
        for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (ext != ".csv" && ext != ".animated" && ext != ".b3d" && ext != ".x") continue;
        assets += (assets.empty() ? "" : ",") + q("assets/" + fs::relative(it->path(), p.package / "assets").generic_string());
    }
    return std::format("{{\"id\":{},\"dir\":{},\"section\":{},\"files\":{{{}}},\"assets\":[{}]}}", q(p.id), q(p.rel), p.section ? "true" : "false", files, assets);
}

// The package manifest with the part's declared components matching its files: a component the
// page wrote (blocks.json from "폐색 계산", interlocking.json …) is added, one it emptied removed.
// Its line is edited as text (the file's layout and comments stay). Empty: unchanged.
std::string syncManifest(const PartInfo& part, const JSON& files) {
    const auto text = readTextFile(part.package / "manifest.json");
    if (!text) return {};
    const std::string key = std::format("\"resource\": \"{}\"", part.id);
    const std::size_t at = text->find(key);
    if (at == std::string::npos) return {};
    const std::size_t open = text->find('[', at), close = text->find(']', open);
    if (open == std::string::npos || close == std::string::npos) return {};
    std::vector<std::string> comps;
    for (std::size_t i = open; (i = text->find('"', i + 1)) < close;) {
        const std::size_t j = text->find('"', i + 1);
        comps.push_back(text->substr(i + 1, j - i - 1));
        i = j;
    }
    bool changed = false;
    for (const auto& [name, t] : files.members()) {
        if (!name.ends_with(".json")) continue;
        const std::string c = name.substr(0, name.size() - 5);
        const bool has = std::ranges::find(comps, c) != comps.end();
        if (!t.string().empty() && !has) comps.push_back(c), changed = true;
        else if (t.string().empty() && has) std::erase(comps, c), changed = true;
    }
    if (!changed) return {};
    std::string list;
    for (const std::string& c : comps) list += (list.empty() ? "" : ", ") + q(c);
    return text->substr(0, open + 1) + list + text->substr(close);
}

// The page's files of `part` (a JSON object: name → text) as overlay entries.
std::map<std::string, std::string> overlayFiles(const PartInfo& part, const JSON& files) {
    std::map<std::string, std::string> out;
    for (const auto& [name, text] : files.members()) {
        if (std::ranges::find_if(kFiles, [&](const char* f) { return name == f; }) == std::end(kFiles)) continue;
        out[part.rel + "/" + name] = text.string();
    }
    return out;
}

// Compiles the world with the page's files and describes the part.
std::string preview(const World& w, const PartInfo& part, const JSON& files) {
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::unique_ptr<content::Source>> sources;
    for (const fs::path& pkg : w.config.packages) {
        auto src = content::openSource(pkg);
        if (!src) return std::format("{{\"ok\":false,\"errors\":[{}]}}", q(src.error()));
        if (pkg == part.package) {
            auto over = overlayFiles(part, files);
            if (const std::string m = syncManifest(part, files); !m.empty()) over["manifest.json"] = m;
            sources.push_back(std::make_unique<OverlaySource>(std::move(*src), std::move(over)));
        }
        else sources.push_back(std::move(*src));
    }
    const content::PackageSet set = content::loadPackageSet(std::move(sources));
    content::MacroNetwork macro;
    content::Report report;
    content::readMacroNetwork(set, macro, report);
    rail::CompileOptions opt;
    opt.select = w.config.select;
    rail::CompileResult r = rail::compile(set, macro, opt);
    // the lines' traversals through the detail (other packages name this part's edges: a split
    // or deleted edge leaves them pointing nowhere)
    if (r.snapshot) {
        content::Report mr;
        (void)rail::verifyMacro(*r.snapshot, macro, mr);
        r.report.errors.insert(r.report.errors.end(), mr.errors.begin(), mr.errors.end());
    }
    // the part's messages first (they name its address or its directory), then a count of the others
    std::string errors, warnings;
    std::size_t otherErrors = 0, otherWarnings = 0;
    const std::string leaf = part.rel.substr(part.rel.find('/') + 1);
    auto mine = [&](const std::string& m) { return m.find(part.id) != std::string::npos || m.find(part.rel) != std::string::npos; };
    for (const std::string& e : r.report.errors) (mine(e) ? (errors += (errors.empty() ? "" : ",") + q(e), 0) : (++otherErrors, 0));
    for (const std::string& e : r.report.warnings) (mine(e) ? (warnings += (warnings.empty() ? "" : ",") + q(e), 0) : (++otherWarnings, 0));
    std::string edges, blocks;
    if (r.snapshot) {
        const rail::RailSnapshot& s = *r.snapshot;
        const auto pi = std::ranges::find_if(s.parts, [&](const rail::Part& p) { return p.id.str() == part.id; });
        if (pi != s.parts.end()) {
            std::map<u32, std::string> local; // edge handle → its name in the part
            for (u32 e = pi->firstEdge; e < pi->firstEdge + pi->edgeCount; ++e) {
                const std::string a = s.edges[e].str();
                const std::string name = a.substr(a.rfind('.') + 1);
                local[e] = name;
                const rail::Alignment al = s.geometry[e].alignment();
                const double len = s.topology.edge(EdgeHandle(e)).length;
                std::string pts;
                const int steps = std::max(1, int(std::ceil(len / 2.0)));
                for (int i = 0; i <= steps; ++i) {
                    const double d = len * i / steps, plan = al.toPlan(d);
                    const rail::AlignmentPoint p = al.atPlan(plan);
                    pts += std::format("{}[{},{},{},{}]", i ? "," : "", n(p.en.x), n(p.en.y), n(d), n(plan));
                }
                const rail::AlignmentPoint p0 = al.atPlan(0.0);
                edges += std::format("{}{}:{{\"length\":{},\"planLength\":{},\"start\":[{},{},{}],\"azimuth\":{},\"pts\":[{}]}}", edges.empty() ? "" : ",", q(name), n(len, 3),
                                     n(al.planLength(), 3), n(p0.en.x, 4), n(p0.en.y, 4), n(p0.height, 4), n(p0.azimuth * 180.0 / 3.14159265358979323846, 8), pts);
            }
            for (const rail::BlockDef& b : s.blocks) {
                std::string list;
                for (const EdgeHandle e : b.edges)
                    if (const auto it = local.find(e.index()); it != local.end()) list += (list.empty() ? "" : ",") + q(it->second);
                if (!list.empty()) blocks += std::format("{}{{\"id\":{},\"edges\":[{}]}}", blocks.empty() ? "" : ",", q(b.id.str()), list);
            }
        }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return std::format("{{\"ok\":{},\"errors\":[{}],\"warnings\":[{}],\"otherErrors\":{},\"otherWarnings\":{},\"edges\":{{{}}},\"blocks\":[{}],\"ms\":{}}}",
                       r.snapshot && r.report.errors.empty() ? "true" : "false", errors, warnings, otherErrors, otherWarnings, edges, blocks, n(ms, 0));
}

// Backups go beside the package (<package>.bak/<its path>): a file left inside it would be one the
// package loader does not know.
fs::path backupOf(const PartInfo& part, const fs::path& file) {
    return part.package.parent_path() / (part.package.filename().string() + ".bak") / fs::relative(file, part.package);
}
void backup(const PartInfo& part, const fs::path& file) {
    std::error_code ec;
    const fs::path b = backupOf(part, file);
    fs::create_directories(b.parent_path(), ec);
    fs::copy_file(file, b, fs::copy_options::overwrite_existing, ec);
}

std::string save(const PartInfo& part, const JSON& files) {
    std::string written;
    for (const auto& [name, text] : files.members()) {
        if (std::ranges::find_if(kFiles, [&](const char* f) { return name == f; }) == std::end(kFiles)) continue;
        const fs::path f = part.dir / name;
        const auto old = readTextFile(f);
        if (old ? *old == text.string() : text.string().empty()) continue;
        std::error_code ec;
        if (old) backup(part, f);
        if (text.string().empty()) {
            fs::remove(f, ec);
        } else {
            std::ofstream out(f, std::ios::binary | std::ios::trunc);
            out << text.string();
            if (!out) return std::format("{{\"ok\":false,\"error\":{}}}", q("cannot write " + f.string()));
        }
        written += (written.empty() ? "" : ",") + q(name);
    }
    if (const std::string m = syncManifest(part, files); !m.empty()) {
        backup(part, part.package / "manifest.json");
        std::ofstream(part.package / "manifest.json", std::ios::binary | std::ios::trunc) << m;
        written += (written.empty() ? "" : ",") + q("manifest.json");
    }
    phx::log::info("Saved {}: {}", part.id, written.empty() ? "nothing changed" : written);
    return std::format("{{\"ok\":true,\"written\":[{}]}}", written);
}

std::string queryValue(const std::string& query, std::string_view key) {
    for (std::size_t at = 0; at <= query.size();) {
        const std::size_t amp = std::min(query.find('&', at), query.size());
        const std::string_view kv(query.data() + at, amp - at);
        if (kv.starts_with(key) && kv.size() > key.size() && kv[key.size()] == '=') {
            std::string v;
            for (std::size_t i = key.size() + 1; i < kv.size(); ++i) {
                if (kv[i] == '%' && i + 2 < kv.size()) v += char(std::stoi(std::string(kv.substr(i + 1, 2)), nullptr, 16)), i += 2;
                else v += kv[i] == '+' ? ' ' : kv[i];
            }
            return v;
        }
        at = amp + 1;
    }
    return {};
}

} // namespace

int main(int argc, char** argv) {
    World w;
    unsigned short port = 8091;
    std::string bind = "127.0.0.1";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) port = static_cast<unsigned short>(std::atoi(argv[++i]));
        else if (a == "--bind" && i + 1 < argc) bind = argv[++i];
        else w.file = a;
    }
    if (w.file.empty() || !fs::exists(w.file)) {
        std::fprintf(stderr, "usage: ots_world_editor <world.json> [--port 8091] [--bind 127.0.0.1]\n");
        return 2;
    }
    const auto cfg = content::loadWorld(w.file);
    if (!cfg) return phx::log::error("ots_world_editor: {}", cfg.error()), 1;
    w.config = *cfg;
    w.parts = findParts(w.config);
    if (w.parts.empty()) return phx::log::error("ots_world_editor: {} has no directory package with facilities or sections", w.file.string()), 1;
    auto server = net::HTTPServer::start(
        bind, port,
        [&](const net::HTTPServer::Request& r) -> net::HTTPServer::Response {
            if (r.method == "GET" && (r.path == "/" || r.path == "/index.html")) return {200, "text/html; charset=utf-8", kPage};
            if (r.header("x-ots-editor") != "1") return {403, "text/plain", "forbidden"};
            if (r.method == "GET" && r.path == "/api/parts") {
                std::string list;
                for (const PartInfo& p : w.parts)
                    list += std::format("{}{{\"id\":{},\"dir\":{},\"section\":{}}}", list.empty() ? "" : ",", q(p.id), q(p.rel), p.section ? "true" : "false");
                return {200, "application/json; charset=utf-8", std::format("{{\"world\":{},\"parts\":[{}]}}", q(w.file.filename().string()), list)};
            }
            if (r.method == "GET" && r.path == "/api/part") {
                const PartInfo* p = findPart(w, queryValue(r.query, "id"));
                if (!p) return {404, "application/json; charset=utf-8", "{\"ok\":false}"};
                return {200, "application/json; charset=utf-8", partFiles(*p)};
            }
            if (r.method == "POST" && (r.path == "/api/preview" || r.path == "/api/save")) {
                const auto j = JSON::parse(r.body);
                if (!j) return {400, "application/json; charset=utf-8", std::format("{{\"ok\":false,\"errors\":[{}]}}", q(j.error()))};
                const PartInfo* p = findPart(w, j->str("id"));
                if (!p) return {404, "application/json; charset=utf-8", "{\"ok\":false,\"errors\":[\"no such part\"]}"};
                return {200, "application/json; charset=utf-8", r.path == "/api/save" ? save(*p, (*j)["files"]) : preview(w, *p, (*j)["files"])};
            }
            return {404, "text/plain", "not found"};
        },
        64u << 20);
    if (!server) return phx::log::error("ots_world_editor: {}", server.error()), 1;
    phx::log::info("World editor: http://{}:{}/  ({}, {} parts)", bind, (*server)->port(), w.file.string(), w.parts.size());
    std::signal(SIGINT, [](int) { gStop = 1; });
    while (!gStop) {
        (*server)->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return 0;
}

namespace {
const char* const kPage =
#include "WorldEditorPage.inc"
    ;
}
