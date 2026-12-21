#include "bve/AssetPack.hpp"

#include "bve/MeshBuilder.hpp"
#include "bve/ObjectLibrary.hpp"
#include "util/Text.hpp"

#include <miniz.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <sstream>

namespace ots {

namespace fs = std::filesystem;

namespace {

constexpr char kMagic[4] = {'O', 'T', 'S', 'A'};
constexpr u32 kNone = 0xFFFFFFFFu;

// a path below `root`, '/'-separated ("" when it is not below it)
std::string packPath(const fs::path& path, const fs::path& root) {
    if (path.empty()) return {};
    const fs::path rel = path.lexically_normal().lexically_relative(root.lexically_normal());
    const std::string s = rel.generic_string();
    return s.empty() || s.starts_with("..") ? std::string() : s;
}

class Writer {
public:
    void u8_(u8 v) { out_.push_back(char(v)); }
    void u16_(u16 v) { put(&v, 2); }
    void u32_(u32 v) { put(&v, 4); }
    void f32_(f32 v) { put(&v, 4); }
    void f64_(double v) { put(&v, 8); }
    void vec3(const glm::vec3& v) { f32_(v.x), f32_(v.y), f32_(v.z); }
    void vec2(const glm::vec2& v) { f32_(v.x), f32_(v.y); }
    // a string of the pool ("" → none)
    void str(const std::string& s, std::map<std::string, u32>& pool) {
        if (s.empty()) return u32_(kNone);
        const auto [it, added] = pool.try_emplace(s, u32(pool.size()));
        u32_(it->second);
    }
    std::string out_;

private:
    void put(const void* p, std::size_t n) {
        static_assert(std::endian::native == std::endian::little, "AssetPack: little-endian hosts only");
        out_.append(static_cast<const char*>(p), n);
    }
};

class Reader {
public:
    Reader(std::string_view b) : b_(b) {}
    bool ok = true;
    u8 u8_() { return take<u8>(); }
    u16 u16_() { return take<u16>(); }
    u32 u32_() { return take<u32>(); }
    f32 f32_() { return take<f32>(); }
    double f64_() { return take<double>(); }
    glm::vec3 vec3() {
        const f32 x = f32_(), y = f32_(), z = f32_();
        return {x, y, z};
    }
    glm::vec2 vec2() {
        const f32 x = f32_(), y = f32_();
        return {x, y};
    }
    [[nodiscard]] std::size_t left() const { return b_.size() - at_; }
    [[nodiscard]] std::size_t at() const { return at_; }

private:
    template <class T>
    T take() {
        T v{};
        if (at_ + sizeof(T) > b_.size()) {
            ok = false;
            return v;
        }
        std::memcpy(&v, b_.data() + at_, sizeof(T));
        at_ += sizeof(T);
        return v;
    }
    std::string_view b_;
    std::size_t at_ = 0;
};

void writeFunction(Writer& w, const std::shared_ptr<Function>& f, std::map<std::string, u32>& pool) {
    if (!f) return w.u16_(0);
    const auto& code = f->code();
    w.u16_(u16(code.size()));
    for (const Function::Instr& in : code) {
        w.u8_(u8(in.op)), w.u8_(in.argc), w.u16_(in.var);
        if (in.op == Function::Op::Const) w.f64_(in.value);
    }
    w.str(f->source(), pool);
}

void writeMaterial(Writer& w, const Material& m, bool doubleSided, const fs::path& root, std::map<std::string, u32>& pool) {
    w.u32_(m.color), w.u32_(m.emissive);
    w.str(packPath(m.texture, root), pool), w.str(packPath(m.normalTexture, root), pool), w.str(packPath(m.ormTexture, root), pool);
    w.u8_(u8((m.colorKey ? 1 : 0) | (doubleSided ? 2 : 0) | (u8(m.blend) << 2) | (u8(m.wrap) << 4)));
    w.u8_(m.keyR), w.u8_(m.keyG), w.u8_(m.keyB);
    w.u16_(m.glowHalfDistance);
    w.f32_(m.roughness), w.f32_(m.metallic), w.f32_(m.normalScale), w.f32_(m.emissiveStrength);
}

void writeMesh(Writer& w, const StaticMesh& mesh, const fs::path& root, std::map<std::string, u32>& pool) {
    w.vec3(mesh.bmin), w.vec3(mesh.bmax);
    w.u32_(u32(mesh.parts.size()));
    for (const SubMesh& p : mesh.parts) {
        writeMaterial(w, p.material, p.doubleSided, root, pool);
        // the same vertex once (the builders give each face its own), normals in 8 bits a component
        auto q = [](f32 c) { return i8(std::clamp(std::lround(c * 127.0f), -127L, 127L)); };
        std::vector<MeshVertex> verts;
        std::vector<u32> remap(p.vertices.size());
        std::map<std::array<u32, 6>, u32> seen;
        for (std::size_t i = 0; i < p.vertices.size(); ++i) {
            const MeshVertex& v = p.vertices[i];
            const u32 n = u32(u8(q(v.normal.x))) | (u32(u8(q(v.normal.y))) << 8) | (u32(u8(q(v.normal.z))) << 16);
            const std::array<u32, 6> key{std::bit_cast<u32>(v.pos.x), std::bit_cast<u32>(v.pos.y), std::bit_cast<u32>(v.pos.z), n, std::bit_cast<u32>(v.uv.x), std::bit_cast<u32>(v.uv.y)};
            const auto [it, added] = seen.try_emplace(key, u32(verts.size()));
            if (added) verts.push_back(v);
            remap[i] = it->second;
        }
        w.u32_(u32(verts.size()));
        for (const MeshVertex& v : verts) {
            w.vec3(v.pos);
            w.u8_(u8(q(v.normal.x))), w.u8_(u8(q(v.normal.y))), w.u8_(u8(q(v.normal.z)));
            w.vec2(v.uv);
        }
        w.u32_(u32(p.indices.size()));
        const bool small = verts.size() <= 0xFFFF;
        w.u8_(small ? 2 : 4);
        for (const u32 i : p.indices) small ? w.u16_(u16(remap[i])) : w.u32_(remap[i]);
    }
}

} // namespace

std::string buildAssetPack(const fs::path& root, AssetPackStats& stats) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root / "assets", ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file()) continue;
        if (ObjectLibrary::kindOf(it->path()) == ObjectKind::Unsupported) continue;
        const std::string ext = lower(it->path().extension().string());
        if (ext == ".glb" || ext == ".gltf") continue; // (already binary)
        files.push_back(it->path());
    }
    std::ranges::sort(files, {}, [&](const fs::path& p) { return packPath(p, root); });
    std::map<std::string, u32> pool;
    std::vector<std::pair<std::string, std::pair<u8, std::string>>> entries; // path, (kind, bytes)
    ObjectLibrary lib; // (the animated objects' states: only their paths are needed)
    for (const fs::path& f : files) {
        stats.sourceBytes += std::size_t(fs::file_size(f, ec));
        Writer w;
        if (ObjectLibrary::kindOf(f) == ObjectKind::Animated) {
            const auto def = loadAnimated(f, lib);
            if (!def) {
                ++stats.failed, stats.problems.push_back(std::format("{}: {}", packPath(f, root), def.error()));
                continue;
            }
            w.u32_(u32(def->parts.size()));
            for (const AnimatedPart& p : def->parts) {
                w.u32_(u32(p.states.size()));
                for (const ObjectId s : p.states) {
                    const std::string rel = s == kNoObject ? std::string() : packPath(lib[s].path, root);
                    if (s != kNoObject && rel.empty()) stats.problems.push_back(std::format("{}: state {} is outside the package", packPath(f, root), lib[s].path.string()));
                    w.str(rel, pool);
                }
                w.vec3(p.position);
                writeFunction(w, p.stateFn, pool);
                for (int a = 0; a < 3; ++a) w.vec3(p.translateDir[std::size_t(a)]), writeFunction(w, p.translateFn[std::size_t(a)], pool);
                for (int a = 0; a < 3; ++a) {
                    w.vec3(p.rotateDir[std::size_t(a)]), writeFunction(w, p.rotateFn[std::size_t(a)], pool);
                    w.f32_(p.rotateDamping[std::size_t(a)].frequency), w.f32_(p.rotateDamping[std::size_t(a)].ratio);
                }
                for (int a = 0; a < 2; ++a) w.vec2(p.textureShiftDir[std::size_t(a)]), writeFunction(w, p.textureShiftFn[std::size_t(a)], pool);
                w.f32_(p.refreshRate);
            }
            ++stats.animated;
            entries.push_back({packPath(f, root), {1, std::move(w.out_)}});
        } else {
            const std::string ext = lower(f.extension().string());
            auto mesh = ext == ".x" ? loadX(f) : loadCsvB3d(f);
            if (!mesh) {
                ++stats.failed, stats.problems.push_back(std::format("{}: {}", packPath(f, root), mesh.error()));
                continue;
            }
            mesh->computeBounds();
            if (!mesh->warning.empty()) stats.problems.push_back(std::format("{}: {}", packPath(f, root), mesh->warning));
            writeMesh(w, *mesh, root, pool);
            entries.push_back({packPath(f, root), {0, std::move(w.out_)}});
        }
        ++stats.objects;
    }
    // the file: header, string pool, entry table, data
    for (const auto& e : entries) pool.try_emplace(e.first, u32(pool.size()));
    std::vector<const std::string*> strings(pool.size());
    for (const auto& [s, i] : pool) strings[i] = &s;
    Writer h;
    h.out_.append(kMagic, 4);
    h.u32_(kAssetPackVersion), h.u32_(u32(strings.size())), h.u32_(u32(entries.size()));
    for (const std::string* s : strings) h.u32_(u32(s->size())), h.out_ += *s;
    u32 offset = 0;
    for (const auto& e : entries) {
        h.u32_(pool.at(e.first)), h.u8_(e.second.first), h.u32_(offset), h.u32_(u32(e.second.second.size()));
        offset += u32(e.second.second.size());
    }
    for (const auto& e : entries) h.out_ += e.second.second;
    // all after the magic and version deflated
    const std::string body = h.out_.substr(8);
    mz_ulong n = mz_compressBound(mz_ulong(body.size()));
    std::string packed(n, '\0');
    if (mz_compress2(reinterpret_cast<unsigned char*>(packed.data()), &n, reinterpret_cast<const unsigned char*>(body.data()), mz_ulong(body.size()), MZ_BEST_COMPRESSION) != MZ_OK) {
        stats.problems.push_back("cannot deflate the pack");
        return {};
    }
    packed.resize(n);
    Writer f;
    f.out_.append(kMagic, 4);
    f.u32_(kAssetPackVersion), f.u32_(u32(body.size()));
    f.out_ += packed;
    stats.packBytes = f.out_.size();
    return std::move(f.out_);
}

Expected<std::shared_ptr<AssetPack>> ensureAssetPack(const AssetPackRequest& req, AssetPackStats* stats) {
    std::error_code ec;
    const fs::path shipped = req.root / "assets.otsassets";
    if (!req.intoPackage && fs::exists(shipped, ec)) return AssetPack::openFile(shipped, req.root); // (the models' sources need not be there)
    if (!fs::is_directory(req.root / "assets", ec)) return std::shared_ptr<AssetPack>();
    // the key: every model's path, size and time, and the format version
    u64 h = 0xcbf29ce484222325ull ^ kAssetPackVersion;
    auto mix = [&](std::string_view s) {
        for (const char c : s) h = (h ^ u8(c)) * 0x100000001b3ull;
    };
    bool any = false;
    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(req.root / "assets", ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file()) files.push_back(it->path());
    std::ranges::sort(files);
    for (const fs::path& f : files) {
        any = any || ObjectLibrary::kindOf(f) != ObjectKind::Unsupported;
        mix(packPath(f, req.root)), mix(std::to_string(fs::file_size(f, ec))), mix(std::to_string(fs::last_write_time(f, ec).time_since_epoch().count()));
    }
    if (!any) return std::shared_ptr<AssetPack>();
    const fs::path file = req.intoPackage ? shipped : req.cacheDir / "assets" / std::format("{:016x}.otsassets", h);
    if (!req.intoPackage && fs::exists(file, ec))
        if (auto p = AssetPack::openFile(file, req.root)) return p;
    AssetPackStats local;
    AssetPackStats& st = stats ? *stats : local;
    std::string bytes = buildAssetPack(req.root, st);
    fs::create_directories(file.parent_path(), ec);
    const fs::path tmp = file.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        if (!out.write(bytes.data(), std::streamsize(bytes.size()))) return Unexpected(std::format("{}: cannot write", tmp.string()));
    }
    fs::rename(tmp, file, ec);
    if (ec) return Unexpected(std::format("{}: {}", file.string(), ec.message()));
    return AssetPack::open(std::move(bytes), req.root);
}

Expected<std::shared_ptr<AssetPack>> AssetPack::open(std::string bytes, fs::path root) {
    auto pack = std::shared_ptr<AssetPack>(new AssetPack());
    pack->root_ = std::move(root);
    if (bytes.size() < 12 || std::memcmp(bytes.data(), kMagic, 4) != 0) return Unexpected(std::string("not an .otsassets file"));
    {
        Reader hr(bytes);
        hr.u32_();
        if (const u32 v = hr.u32_(); v != kAssetPackVersion) return Unexpected(std::format("version {} (this build reads {})", v, kAssetPackVersion));
        const u32 raw = hr.u32_();
        if (raw > (u32(1) << 30)) return Unexpected(std::string("damaged header"));
        std::string body(raw, '\0');
        mz_ulong n = raw;
        if (mz_uncompress(reinterpret_cast<unsigned char*>(body.data()), &n, reinterpret_cast<const unsigned char*>(bytes.data() + 12), mz_ulong(bytes.size() - 12)) != MZ_OK || n != raw)
            return Unexpected(std::string("cannot inflate"));
        pack->bytes_ = std::string("OTSA\0\0\0\0", 8) + body; // (the offsets below count from the magic)
    }
    Reader r(pack->bytes_);
    r.u32_(), r.u32_();
    const u32 nStrings = r.u32_(), nEntries = r.u32_();
    if (nStrings > r.left() || nEntries > r.left()) return Unexpected(std::string("damaged header"));
    for (u32 i = 0; i < nStrings && r.ok; ++i) {
        const u32 n = r.u32_();
        if (n > r.left()) return Unexpected(std::string("damaged string pool"));
        pack->strings_.emplace_back(pack->bytes_.data() + r.at(), n);
        for (u32 k = 0; k < n; ++k) r.u8_();
    }
    std::vector<std::pair<std::string, Entry>> table;
    for (u32 i = 0; i < nEntries && r.ok; ++i) {
        const u32 name = r.u32_();
        Entry e;
        e.kind = r.u8_(), e.offset = r.u32_(), e.size = r.u32_();
        if (name >= pack->strings_.size() || e.kind > 1) return Unexpected(std::string("damaged entry table"));
        table.emplace_back(pack->strings_[name], e);
    }
    if (!r.ok) return Unexpected(std::string("truncated"));
    const std::size_t data = r.at();
    for (auto& [name, e] : table) {
        e.offset += data;
        if (e.offset + e.size > pack->bytes_.size()) return Unexpected(std::format("entry {} past the end", name));
        pack->entries_.emplace(name, e);
    }
    return pack;
}

Expected<std::shared_ptr<AssetPack>> AssetPack::openFile(const fs::path& file, fs::path root) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return Unexpected(std::format("{}: cannot read", file.string()));
    std::ostringstream ss;
    ss << in.rdbuf();
    auto p = open(std::move(ss).str(), std::move(root));
    if (!p) return Unexpected(std::format("{}: {}", file.string(), p.error()));
    return p;
}

const AssetPack::Entry* AssetPack::find(const fs::path& path) const {
    const auto it = entries_.find(packPath(path, root_));
    return it == entries_.end() ? nullptr : &it->second;
}

bool AssetPack::has(const fs::path& path) const { return find(path) != nullptr; }

Expected<StaticMesh> AssetPack::mesh(const fs::path& path) const {
    const Entry* e = find(path);
    if (!e || e->kind != 0) return Unexpected(std::string("not a static object of the pack"));
    Reader r(std::string_view(bytes_).substr(e->offset, e->size));
    auto text = [&](u32 i) { return i < strings_.size() ? (root_ / strings_[i]).string() : std::string(); };
    StaticMesh m;
    m.bmin = r.vec3(), m.bmax = r.vec3();
    const u32 nParts = r.u32_();
    if (nParts > r.left()) return Unexpected(std::string("damaged mesh"));
    for (u32 k = 0; k < nParts && r.ok; ++k) {
        SubMesh p;
        Material& mt = p.material;
        mt.color = r.u32_(), mt.emissive = r.u32_();
        mt.texture = text(r.u32_()), mt.normalTexture = text(r.u32_()), mt.ormTexture = text(r.u32_());
        const u8 flags = r.u8_();
        mt.colorKey = flags & 1, p.doubleSided = flags & 2, mt.blend = MaterialBlend((flags >> 2) & 3), mt.wrap = WrapMode((flags >> 4) & 3);
        mt.keyR = r.u8_(), mt.keyG = r.u8_(), mt.keyB = r.u8_();
        mt.glowHalfDistance = r.u16_();
        mt.roughness = r.f32_(), mt.metallic = r.f32_(), mt.normalScale = r.f32_(), mt.emissiveStrength = r.f32_();
        const u32 nv = r.u32_();
        if (std::size_t(nv) * 23 > r.left()) return Unexpected(std::string("damaged mesh"));
        p.vertices.resize(nv);
        for (MeshVertex& v : p.vertices) {
            v.pos = r.vec3();
            const f32 x = f32(i8(r.u8_())), y = f32(i8(r.u8_())), z = f32(i8(r.u8_()));
            const glm::vec3 n(x, y, z);
            v.normal = glm::length(n) > 0.0f ? glm::normalize(n) : glm::vec3(0.0f, 1.0f, 0.0f);
            v.uv = r.vec2();
        }
        const u32 ni = r.u32_();
        const u8 width = r.u8_();
        if ((width != 2 && width != 4) || std::size_t(ni) * width > r.left()) return Unexpected(std::string("damaged mesh"));
        p.indices.resize(ni);
        for (u32& i : p.indices) {
            i = width == 2 ? r.u16_() : r.u32_();
            if (i >= nv) return Unexpected(std::string("damaged mesh: index out of range"));
        }
        m.parts.push_back(std::move(p));
    }
    if (!r.ok) return Unexpected(std::string("truncated mesh"));
    return m;
}

Expected<AnimatedDef> AssetPack::animated(const fs::path& path, ObjectLibrary& lib) const {
    const Entry* e = find(path);
    if (!e || e->kind != 1) return Unexpected(std::string("not an animated object of the pack"));
    Reader r(std::string_view(bytes_).substr(e->offset, e->size));
    auto fn = [&]() -> std::shared_ptr<Function> {
        const u16 n = r.u16_();
        if (n == 0) return nullptr;
        std::vector<Function::Instr> code(n);
        for (Function::Instr& in : code) {
            in.op = Function::Op(r.u8_()), in.argc = r.u8_(), in.var = r.u16_();
            if (in.op == Function::Op::Const) in.value = r.f64_();
        }
        const u32 src = r.u32_();
        auto f = Function::fromCode(std::move(code), src < strings_.size() ? strings_[src] : std::string());
        if (!f) r.ok = false;
        return f;
    };
    AnimatedDef def;
    const u32 nParts = r.u32_();
    if (nParts > r.left()) return Unexpected(std::string("damaged animated object"));
    for (u32 k = 0; k < nParts && r.ok; ++k) {
        AnimatedPart p;
        const u32 ns = r.u32_();
        if (std::size_t(ns) * 4 > r.left()) return Unexpected(std::string("damaged animated object"));
        for (u32 s = 0; s < ns; ++s) {
            const u32 i = r.u32_();
            p.states.push_back(i < strings_.size() ? lib.intern(root_ / strings_[i]) : kNoObject);
        }
        p.position = r.vec3();
        p.stateFn = fn();
        for (int a = 0; a < 3; ++a) p.translateDir[std::size_t(a)] = r.vec3(), p.translateFn[std::size_t(a)] = fn();
        for (int a = 0; a < 3; ++a) {
            p.rotateDir[std::size_t(a)] = r.vec3(), p.rotateFn[std::size_t(a)] = fn();
            p.rotateDamping[std::size_t(a)].frequency = r.f32_(), p.rotateDamping[std::size_t(a)].ratio = r.f32_();
        }
        for (int a = 0; a < 2; ++a) p.textureShiftDir[std::size_t(a)] = r.vec2(), p.textureShiftFn[std::size_t(a)] = fn();
        p.refreshRate = r.f32_();
        def.parts.push_back(std::move(p));
    }
    if (!r.ok) return Unexpected(std::string("damaged animated object"));
    return def;
}

} // namespace ots
