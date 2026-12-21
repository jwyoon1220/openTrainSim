#include "rail/Cache.hpp"
#include "util/Text.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <random>

namespace ots::rail {

namespace {

// Bump when the compiler's output for the same input changes.
constexpr std::string_view kCompilerVersion = "ots-rail-compiler 1";
constexpr u32 kEndianTag = 0x01020304u;
constexpr std::size_t kAlign = 64, kHeaderSize = 40, kSectionEntry = 32;

enum Kind : u32 {
    StrBlob = 1, StrOffsets, Nodes, Edges, Switches, Transitions, Conditions, Frames, Geometry, HElems, VElems, Cant, Attributes,
    Ports, Signals, Platforms, Blocks, BlockEdges, Routes, RouteSteps, RouteSwitches, Parts, EdgeParts, LrsRefs, LrsIntervals, LrsEquations, Signs, Neutrals, Objects,
    KindEnd
};
// bytes per record of each kind (0: the blob, any size)
constexpr std::array<std::size_t, KindEnd> kRecord{0, 0, 4, 4, 24, 8, 16, 8, 24, 64, 32, 24, 16, 48, 12, 32, 36, 12, 4, 28, 8, 8, 40, 4, 28, 40, 32, 32, 24, 80};

void put32(std::string& o, u32 v) {
    for (int i = 0; i < 4; ++i) o.push_back(char((v >> (8 * i)) & 0xFF));
}
void put64(std::string& o, u64 v) {
    for (int i = 0; i < 8; ++i) o.push_back(char((v >> (8 * i)) & 0xFF));
}
void putf(std::string& o, double v) { put64(o, std::bit_cast<u64>(v)); }

class Writer {
public:
    u32 str(const std::string& s) {
        const auto [it, added] = ids_.try_emplace(s, u32(offsets_.size()));
        if (added) offsets_.push_back(u32(blob_.size())), blob_ += s;
        return it->second;
    }
    u32 str(const Address& a) { return str(a.str()); }
    std::string& sec(Kind k) { return data_[k]; }
    void count(Kind k, u64 n) { counts_[k] = n; }
    // The string table, once every other section is filled.
    void finish() {
        std::vector<u32> offs = offsets_;
        offs.push_back(u32(blob_.size()));
        data_[StrBlob] = blob_, counts_[StrBlob] = blob_.size();
        data_[StrOffsets].clear();
        for (const u32 v : offs) put32(data_[StrOffsets], v);
        counts_[StrOffsets] = offs.size();
    }
    std::array<std::string, KindEnd> data_;
    std::array<u64, KindEnd> counts_{};

private:
    std::map<std::string, u32> ids_;
    std::vector<u32> offsets_;
    std::string blob_;
};

void encode(const RailSnapshot& s, Writer& w) {
    const Topology& t = s.topology;
    for (const Address& n : s.nodes) put32(w.sec(Nodes), w.str(n));
    w.count(Nodes, s.nodes.size());
    for (u32 e = 0; e < t.edgeCount(); ++e) {
        const Topology::Edge& x = t.edge(EdgeHandle(e));
        std::string& o = w.sec(Edges);
        put32(o, x.from.index()), put32(o, x.to.index()), put32(o, w.str(s.edges[e])), put32(o, 0), putf(o, x.length);
    }
    w.count(Edges, t.edgeCount());
    for (u32 i = 0; i < t.switchCount(); ++i) put32(w.sec(Switches), w.str(s.switches[i])), put32(w.sec(Switches), t.switchStates(SwitchHandle(i)));
    w.count(Switches, t.switchCount());
    u64 nt = 0, nc = 0;
    for (u32 p = 0; p < t.portCount(); ++p)
        for (const Topology::Transition& x : t.transitionsFrom(PortHandle(p))) {
            std::string& o = w.sec(Transitions);
            put32(o, x.from.index()), put32(o, x.to.index()), put32(o, u32(nc)), put32(o, x.condCount), ++nt;
            for (const SwitchCond& c : t.conditions(x)) put32(w.sec(Conditions), c.sw.index()), put32(w.sec(Conditions), c.state), ++nc;
        }
    w.count(Transitions, nt), w.count(Conditions, nc);
    for (const PartFrame& f : s.frames) putf(w.sec(Frames), f.origin.lat), putf(w.sec(Frames), f.origin.lon), putf(w.sec(Frames), f.origin.height);
    w.count(Frames, s.frames.size());
    u64 nh = 0, nv = 0, ncant = 0;
    for (const EdgeGeometry& g : s.geometry) {
        std::string& o = w.sec(Geometry);
        put32(o, g.frame), put32(o, u32(nh)), put32(o, u32(g.horizontal.size())), put32(o, u32(nv)), put32(o, u32(g.vertical.size())), put32(o, u32(ncant)),
            put32(o, u32(g.cant.size())), put32(o, 0);
        putf(o, g.start.x), putf(o, g.start.y), putf(o, g.start.z), putf(o, g.azimuth);
        for (const HorizontalElement& h : g.horizontal) {
            std::string& q = w.sec(HElems);
            put32(q, u32(h.kind)), put32(q, 0), putf(q, h.length), putf(q, h.k0), putf(q, h.k1), ++nh;
        }
        for (const VerticalElement& v : g.vertical) putf(w.sec(VElems), v.length), putf(w.sec(VElems), v.grade0), putf(w.sec(VElems), v.grade1), ++nv;
        for (const glm::dvec2& c : g.cant) putf(w.sec(Cant), c.x), putf(w.sec(Cant), c.y), ++ncant;
    }
    w.count(Geometry, s.geometry.size()), w.count(HElems, nh), w.count(VElems, nv), w.count(Cant, ncant);
    for (const EdgeAttributes& a : s.attributes) {
        std::string& o = w.sec(Attributes);
        put32(o, u32(a.gauges[0]) | (u32(a.gauges[1]) << 16)), put32(o, w.str(a.electrification)), put32(o, w.str(a.signalling)), put32(o, u32(a.allowed));
        putf(o, a.maxSpeed), putf(o, a.axleLoad), putf(o, a.maxHeight), putf(o, a.maxWidth);
        put32(o, a.track), put32(o, a.main ? 1u : 0u);
    }
    w.count(Attributes, s.attributes.size());
    for (const NamedPort& p : s.ports) put32(w.sec(Ports), w.str(p.id)), put32(w.sec(Ports), p.port.index()), put32(w.sec(Ports), p.joined.v);
    w.count(Ports, s.ports.size());
    for (const SignalDef& x : s.signals) {
        std::string& o = w.sec(Signals);
        put32(o, w.str(x.id)), put32(o, x.at.edge.index()), put32(o, u32(x.facing)), put32(o, w.str(x.kind)), put32(o, x.aspects), put32(o, w.str(x.track)), putf(o, x.at.offset);
    }
    w.count(Signals, s.signals.size());
    for (const PlatformDef& x : s.platforms) {
        std::string& o = w.sec(Platforms);
        put32(o, w.str(x.id)), put32(o, x.edge.index()), put32(o, u32(i32(x.side))), put32(o, x.part), put32(o, x.screenDoors ? 1u : 0u), put32(o, x.number), putf(o, x.from), putf(o, x.to);
    }
    w.count(Platforms, s.platforms.size());
    for (const SignDef& x : s.signs) {
        std::string& o = w.sec(Signs);
        put32(o, w.str(x.id)), put32(o, x.at.edge.index()), put32(o, u32(x.facing)), put32(o, w.str(x.kind)), put32(o, w.str(x.text)), put32(o, 0), putf(o, x.at.offset);
    }
    w.count(Signs, s.signs.size());
    for (const NeutralSectionDef& x : s.neutralSections) {
        std::string& o = w.sec(Neutrals);
        put32(o, w.str(x.id)), put32(o, x.edge.index()), putf(o, x.from), putf(o, x.to);
    }
    w.count(Neutrals, s.neutralSections.size());
    for (const ObjectDef& x : s.objects) {
        std::string& o = w.sec(Objects);
        put32(o, w.str(x.id)), put32(o, x.at.edge.index()), put32(o, u32(x.facing)), put32(o, w.str(x.file)), put32(o, x.part), put32(o, x.signal), put32(o, x.platform), put32(o, 0);
        putf(o, x.at.offset), putf(o, x.x), putf(o, x.y), putf(o, x.yaw), putf(o, x.to), putf(o, x.every);
    }
    w.count(Objects, s.objects.size());
    u64 nbe = 0;
    for (const BlockDef& x : s.blocks) {
        put32(w.sec(Blocks), w.str(x.id)), put32(w.sec(Blocks), u32(nbe)), put32(w.sec(Blocks), u32(x.edges.size()));
        for (const EdgeHandle e : x.edges) put32(w.sec(BlockEdges), e.index()), ++nbe;
    }
    w.count(Blocks, s.blocks.size()), w.count(BlockEdges, nbe);
    u64 nst = 0, nsw = 0;
    for (const RouteDef& x : s.routes) {
        std::string& o = w.sec(Routes);
        put32(o, w.str(x.id)), put32(o, x.entry), put32(o, x.exit ? *x.exit : Handle<void>::kInvalid), put32(o, u32(nst)), put32(o, u32(x.path.size())),
            put32(o, u32(nsw)), put32(o, u32(x.switches.size()));
        for (const Step& st : x.path) put32(w.sec(RouteSteps), st.edge.index()), put32(w.sec(RouteSteps), u32(st.dir)), ++nst;
        for (const SwitchCond& c : x.switches) put32(w.sec(RouteSwitches), c.sw.index()), put32(w.sec(RouteSwitches), c.state), ++nsw;
    }
    w.count(Routes, s.routes.size()), w.count(RouteSteps, nst), w.count(RouteSwitches, nsw);
    for (const Part& p : s.parts) {
        std::string& o = w.sec(Parts);
        put32(o, w.str(p.id)), put32(o, w.str(p.uuid)), put32(o, w.str(p.package)), put32(o, p.section), put32(o, p.frame), put32(o, p.firstEdge), put32(o, p.edgeCount);
        for (const Completeness c : p.completeness) o.push_back(char(c));
        o.append(12 - p.completeness.size(), '\0');
    }
    w.count(Parts, s.parts.size());
    for (const u32 p : s.edgePart) put32(w.sec(EdgeParts), p);
    w.count(EdgeParts, s.edgePart.size());
    u64 ni = 0, ne = 0;
    for (u32 r = 0; r < s.lrs.size(); ++r) {
        const LRSReference& x = s.lrs.reference(r);
        std::string& o = w.sec(LrsRefs);
        put32(o, w.str(x.line)), put32(o, w.str(x.id)), put32(o, w.str(x.unit)), put32(o, u32(ni)), put32(o, u32(x.intervals.size())), put32(o, u32(ne)),
            put32(o, u32(x.equations.size()));
        for (const LRSInterval& v : x.intervals) {
            std::string& q = w.sec(LrsIntervals);
            put32(q, v.edge.index()), put32(q, w.str(v.track)), putf(q, v.lo), putf(q, v.hi), putf(q, v.c0), putf(q, v.c1), ++ni;
        }
        for (const LRSEquation& q : x.equations) {
            std::string& z = w.sec(LrsEquations);
            put32(z, q.at.edge.index()), put32(z, 0), putf(z, q.at.offset), putf(z, q.before), putf(z, q.after), ++ne;
        }
    }
    w.count(LrsRefs, s.lrs.size()), w.count(LrsIntervals, ni), w.count(LrsEquations, ne);
    w.finish();
}

// The infraHash: every section's kind, count, size and bytes.
u64 hashSections(const std::array<std::string_view, KindEnd>& data, const std::array<u64, KindEnd>& counts) {
    u64 h = fnv1a("");
    for (u32 k = 1; k < KindEnd; ++k) {
        std::string n;
        put32(n, k), put64(n, counts[k]), put64(n, data[k].size());
        h = fnv1a(n, h);
        h = fnv1a(data[k], h);
    }
    return h;
}
u64 hashSections(const Writer& w) {
    std::array<std::string_view, KindEnd> views;
    for (u32 k = 0; k < KindEnd; ++k) views[k] = w.data_[k];
    return hashSections(views, w.counts_);
}

// Bounds-checked little-endian reads of one section.
class Cursor {
public:
    Cursor(std::string_view d) : d_(d) {}
    u32 u() {
        if (pos_ + 4 > d_.size()) return bad_ = true, 0;
        u32 v = 0;
        for (int i = 3; i >= 0; --i) v = (v << 8) | u8(d_[pos_ + std::size_t(i)]);
        pos_ += 4;
        return v;
    }
    u64 q() {
        const u64 lo = u(), hi = u();
        return lo | (hi << 32);
    }
    double f() { return std::bit_cast<double>(q()); }
    u8 b() {
        if (pos_ + 1 > d_.size()) return bad_ = true, 0;
        return u8(d_[pos_++]);
    }
    void skip(std::size_t n) { pos_ + n > d_.size() ? void(bad_ = true) : void(pos_ += n); }
    bool bad_ = false;

private:
    std::string_view d_;
    std::size_t pos_ = 0;
};

} // namespace

u64 fnv1a(std::string_view bytes, u64 h) {
    for (const char c : bytes) h = (h ^ u8(c)) * 0x100000001b3ull;
    return h;
}

u64 compilerHash() { return fnv1a(std::format("{} / cache {}", kCompilerVersion, kCacheVersion)); }

CompileResult compileCachedLazy(const content::PackageSet& set, const content::MacroNetwork& macro, const CompileOptions& options, const std::filesystem::path& dir,
                                std::size_t budget) {
    const std::filesystem::path file = dir / (hex64(inputHash(set, options)) + ".otscache");
    if (auto lazy = openCacheLazy(file, budget)) { // a hit: the skeleton, geometry by part
        CompileResult r;
        r.snapshot = std::move(*lazy);
        std::filesystem::path notes = file;
        notes.replace_extension(".warnings.txt");
        std::ifstream w(notes, std::ios::binary);
        for (std::string line; std::getline(w, line);)
            if (!line.empty()) r.report.warnings.push_back(std::move(line));
        return r;
    }
    CompileResult r = compileCached(set, macro, options, dir); // compiled (and written): whole
    return r;
}

std::string hex64(u64 v) { return std::format("{:016x}", v); }

u64 infraHash(const RailSnapshot& s) {
    Writer w;
    encode(s, w);
    return hashSections(w);
}

std::string writeCache(const RailSnapshot& s) {
    Writer w;
    encode(s, w);
    const u64 infra = hashSections(w);
    std::string out = "OTSCACHE";
    put32(out, kCacheVersion), put32(out, kEndianTag), put64(out, compilerHash()), put64(out, infra);
    put32(out, KindEnd - 1), put32(out, 0);
    std::size_t at = kHeaderSize + kSectionEntry * (KindEnd - 1);
    auto aligned = [](std::size_t x) { return (x + kAlign - 1) / kAlign * kAlign; };
    at = aligned(at);
    for (u32 k = 1; k < KindEnd; ++k) {
        put32(out, k), put32(out, u32(kAlign)), put64(out, at), put64(out, w.data_[k].size()), put64(out, w.counts_[k]);
        at = aligned(at + w.data_[k].size());
    }
    for (u32 k = 1; k < KindEnd; ++k) {
        out.resize(aligned(out.size()), '\0');
        out += w.data_[k];
    }
    return out;
}

namespace {
// Where each edge's elements are in the element sections (a lazily opened cache).
struct ElementRanges {
    u32 hf, hn, vf, vn, cf, cn;
};
struct LazyInfo {
    std::array<u64, KindEnd> offset{}, count{};
    std::vector<ElementRanges> ranges; // per edge
};
Expected<RailSnapshot> readCacheImpl(std::string_view bytes, LazyInfo* lazy);

// Reads a part's elements from the cache file (openCacheLazy).
class FileGeometryLoader final : public RailSnapshot::GeometryLoader {
public:
    FileGeometryLoader(std::filesystem::path file, LazyInfo info) : file_(std::move(file)), info_(std::move(info)) {}
    Expected<void> load(u32 part, std::vector<EdgeGeometry>& geometry, const std::vector<Part>& parts) override {
        const Part& p = parts[part];
        if (p.edgeCount == 0) return {};
        const ElementRanges& a = info_.ranges[p.firstEdge];
        const ElementRanges& b = info_.ranges[p.firstEdge + p.edgeCount - 1];
        std::ifstream in(file_, std::ios::binary);
        if (!in) return Unexpected(std::format("otscache {}: cannot open", file_.string()));
        // one block per section: the part's edges are consecutive, so are their elements
        auto block = [&](Kind k, u32 first, u32 end) -> std::string {
            std::string d(std::size_t(end - first) * kRecord[k], '\0');
            in.seekg(std::streamoff(info_.offset[k] + u64(first) * kRecord[k]));
            in.read(d.data(), std::streamsize(d.size()));
            return in ? d : std::string();
        };
        const std::string hd = block(HElems, a.hf, b.hf + b.hn), vd = block(VElems, a.vf, b.vf + b.vn), cd = block(Cant, a.cf, b.cf + b.cn);
        if (hd.size() != std::size_t(b.hf + b.hn - a.hf) * kRecord[HElems]) return Unexpected(std::format("otscache {}: part {} geometry unreadable", file_.string(), part));
        for (u32 e = p.firstEdge; e < p.firstEdge + p.edgeCount; ++e) {
            const ElementRanges& r = info_.ranges[e];
            EdgeGeometry& g = geometry[e];
            g.horizontal.clear(), g.vertical.clear(), g.cant.clear();
            Cursor ch(std::string_view(hd).substr(std::size_t(r.hf - a.hf) * kRecord[HElems], std::size_t(r.hn) * kRecord[HElems]));
            for (u32 i = 0; i < r.hn; ++i) {
                HorizontalElement x;
                const u32 kind = ch.u();
                ch.u();
                x.kind = HorizontalElement::Kind(kind), x.length = ch.f(), x.k0 = ch.f(), x.k1 = ch.f();
                if (kind > 2 || !(x.length > 0.0)) return Unexpected(std::format("otscache {}: part {} element", file_.string(), part));
                g.horizontal.push_back(x);
            }
            Cursor cv(std::string_view(vd).substr(std::size_t(r.vf - a.vf) * kRecord[VElems], std::size_t(r.vn) * kRecord[VElems]));
            for (u32 i = 0; i < r.vn; ++i) {
                const double l = cv.f(), g0 = cv.f(), g1 = cv.f();
                g.vertical.push_back({l, g0, g1});
            }
            Cursor cc(std::string_view(cd).substr(std::size_t(r.cf - a.cf) * kRecord[Cant], std::size_t(r.cn) * kRecord[Cant]));
            for (u32 i = 0; i < r.cn; ++i) {
                const double x = cc.f();
                g.cant.emplace_back(x, cc.f());
            }
            if (ch.bad_ || cv.bad_ || cc.bad_) return Unexpected(std::format("otscache {}: part {} truncated", file_.string(), part));
        }
        return {};
    }

private:
    std::filesystem::path file_;
    LazyInfo info_;
};
} // namespace

Expected<RailSnapshot> readCache(std::string_view bytes) { return readCacheImpl(bytes, nullptr); }

Expected<RailSnapshot> openCacheLazy(const std::filesystem::path& file, std::size_t budget) {
    auto read = readBinaryFile(file);
    if (!read) return Unexpected(std::format("otscache: cannot open {}", file.string()));
    std::string bytes = std::move(*read);
    LazyInfo info;
    auto s = readCacheImpl(bytes, &info); // checked whole (hash, every range); the elements stay in the file
    if (!s) return s;
    bytes = {};
    s->setGeometryLoader(std::make_shared<FileGeometryLoader>(file, std::move(info)), budget);
    return s;
}

namespace {
Expected<RailSnapshot> readCacheImpl(std::string_view bytes, LazyInfo* lazy) {
    auto bad = [](std::string why) { return Unexpected("otscache: " + why); };
    if (bytes.size() < kHeaderSize || bytes.substr(0, 8) != "OTSCACHE") return bad("not a cache file");
    Cursor h(bytes.substr(8, kHeaderSize - 8));
    const u32 version = h.u(), endian = h.u();
    const u64 compiler = h.q(), infra = h.q();
    const u32 sections = h.u();
    h.u();
    if (endian != kEndianTag) return bad("other byte order");
    if (version != kCacheVersion) return bad(std::format("version {} (this build writes {})", version, kCacheVersion));
    if (compiler != compilerHash()) return bad("written by another compiler version");
    if (sections != KindEnd - 1 || bytes.size() < kHeaderSize + std::size_t(sections) * kSectionEntry) return bad("section table");
    std::array<std::string_view, KindEnd> data{};
    std::array<u64, KindEnd> count{};
    Cursor t(bytes.substr(kHeaderSize, std::size_t(sections) * kSectionEntry));
    for (u32 i = 0; i < sections; ++i) {
        const u32 kind = t.u(), align = t.u();
        const u64 offset = t.q(), size = t.q(), n = t.q();
        if (kind != i + 1 || align != kAlign || offset % kAlign || offset > bytes.size() || size > bytes.size() - offset) return bad(std::format("section {}: bounds", i + 1));
        if (kRecord[kind] ? size != n * kRecord[kind] || n > size : size != n) return bad(std::format("section {}: size {} for {} records", kind, size, n));
        data[kind] = bytes.substr(std::size_t(offset), std::size_t(size));
        count[kind] = n;
        if (lazy) lazy->offset[kind] = offset, lazy->count[kind] = n;
    }
    if (hashSections(data, count) != infra) return bad("content does not match its hash"); // integrity, without copying
    // strings
    std::vector<std::string> strs;
    {
        Cursor c(data[StrOffsets]);
        std::vector<u32> offs(static_cast<std::size_t>(count[StrOffsets]));
        for (u32& o : offs) o = c.u();
        if (offs.empty() || offs.back() != data[StrBlob].size()) return bad("string table");
        for (std::size_t i = 0; i + 1 < offs.size(); ++i) {
            if (offs[i] > offs[i + 1]) return bad("string table order");
            strs.emplace_back(data[StrBlob].substr(offs[i], offs[i + 1] - offs[i]));
        }
    }
    std::string why;
    auto str = [&](u32 i) -> std::string {
        if (i >= strs.size()) return why = "string index", std::string();
        return strs[i];
    };
    auto addr = [&](u32 i) -> Address {
        const auto a = content::parseAddress(str(i));
        if (!a) return why = std::format("address '{}'", str(i)), Address{};
        return *a;
    };
    auto idx = [&](u32 v, u64 limit, std::string_view what) {
        if (v >= limit) why = std::format("{} index {} ≥ {}", what, v, limit);
        return v;
    };
    RailSnapshot s;
    const u64 nNodes = count[Nodes], nEdges = count[Edges], nSw = count[Switches], nPorts = nEdges * 2;
    Topology::Builder b;
    {
        Cursor c(data[Nodes]);
        for (u64 i = 0; i < nNodes; ++i) s.nodes.push_back(addr(c.u())), b.addNode();
    }
    {
        Cursor c(data[Edges]);
        for (u64 i = 0; i < nEdges; ++i) {
            const u32 from = idx(c.u(), nNodes, "node"), to = idx(c.u(), nNodes, "node");
            s.edges.push_back(addr(c.u()));
            c.u();
            b.addEdge(NodeHandle(from), NodeHandle(to), c.f());
        }
    }
    {
        Cursor c(data[Switches]);
        for (u64 i = 0; i < nSw; ++i) {
            s.switches.push_back(addr(c.u()));
            const u32 st = c.u();
            if (st > 255) why = "switch states";
            b.addSwitch(u8(st));
        }
    }
    {
        std::vector<SwitchCond> conds;
        Cursor c(data[Conditions]);
        for (u64 i = 0; i < count[Conditions]; ++i) {
            const u32 sw = idx(c.u(), nSw, "switch"), st = c.u();
            if (st > 255) why = "condition state";
            conds.push_back({SwitchHandle(sw), u8(st)});
        }
        Cursor t2(data[Transitions]);
        for (u64 i = 0; i < count[Transitions]; ++i) {
            const u32 from = idx(t2.u(), nPorts, "port"), to = idx(t2.u(), nPorts, "port"), first = t2.u(), n = t2.u();
            if (u64(first) + n > conds.size()) {
                why = "condition range";
                break;
            }
            b.addTransition(PortHandle(from), PortHandle(to), std::span(conds).subspan(first, n));
        }
    }
    if (!why.empty()) return bad(why);
    auto topo = b.build();
    if (!topo) return bad(topo.error());
    s.topology = std::move(*topo);
    {
        Cursor c(data[Frames]);
        for (u64 i = 0; i < count[Frames]; ++i) {
            PartFrame f;
            f.origin.lat = c.f(), f.origin.lon = c.f(), f.origin.height = c.f();
            if (!(std::abs(f.origin.lat) <= 85.0) || !(std::abs(f.origin.lon) <= 180.0)) why = "frame origin";
            s.frames.push_back(f);
        }
    }
    if (lazy) { // only where each edge's elements are (checked); read per part later
        if (count[Geometry] != nEdges) why = "geometry count";
        Cursor c(data[Geometry]);
        for (u64 i = 0; i < count[Geometry] && why.empty(); ++i) {
            EdgeGeometry g;
            g.frame = idx(c.u(), count[Frames], "frame");
            ElementRanges r{};
            r.hf = c.u(), r.hn = c.u(), r.vf = c.u(), r.vn = c.u(), r.cf = c.u(), r.cn = c.u();
            c.u();
            g.start.x = c.f(), g.start.y = c.f(), g.start.z = c.f(), g.azimuth = c.f();
            if (u64(r.hf) + r.hn > count[HElems] || u64(r.vf) + r.vn > count[VElems] || u64(r.cf) + r.cn > count[Cant] || r.hn == 0 ||
                (i > 0 && (r.hf != lazy->ranges.back().hf + lazy->ranges.back().hn || r.vf != lazy->ranges.back().vf + lazy->ranges.back().vn ||
                           r.cf != lazy->ranges.back().cf + lazy->ranges.back().cn))) {
                why = "geometry ranges";
                break;
            }
            lazy->ranges.push_back(r);
            s.geometry.push_back(std::move(g));
        }
    } else {
        std::vector<HorizontalElement> hs;
        Cursor ch(data[HElems]);
        for (u64 i = 0; i < count[HElems]; ++i) {
            HorizontalElement x;
            const u32 kind = ch.u();
            ch.u();
            if (kind > 2) why = "element kind";
            x.kind = HorizontalElement::Kind(kind), x.length = ch.f(), x.k0 = ch.f(), x.k1 = ch.f();
            if (!(x.length > 0.0)) why = "element length";
            hs.push_back(x);
        }
        std::vector<VerticalElement> vs;
        Cursor cv(data[VElems]);
        for (u64 i = 0; i < count[VElems]; ++i) vs.push_back({cv.f(), cv.f(), cv.f()});
        std::vector<glm::dvec2> cs;
        Cursor cc(data[Cant]);
        for (u64 i = 0; i < count[Cant]; ++i) {
            const double x = cc.f();
            cs.emplace_back(x, cc.f());
        }
        if (count[Geometry] != nEdges) why = "geometry count";
        Cursor c(data[Geometry]);
        for (u64 i = 0; i < count[Geometry] && why.empty(); ++i) {
            EdgeGeometry g;
            g.frame = idx(c.u(), count[Frames], "frame");
            const u32 hf = c.u(), hn = c.u(), vf = c.u(), vn = c.u(), cf = c.u(), cn = c.u();
            c.u();
            g.start.x = c.f(), g.start.y = c.f(), g.start.z = c.f(), g.azimuth = c.f();
            if (u64(hf) + hn > hs.size() || u64(vf) + vn > vs.size() || u64(cf) + cn > cs.size() || hn == 0) {
                why = "geometry ranges";
                break;
            }
            g.horizontal.assign(hs.begin() + hf, hs.begin() + hf + hn);
            g.vertical.assign(vs.begin() + vf, vs.begin() + vf + vn);
            g.cant.assign(cs.begin() + cf, cs.begin() + cf + cn);
            s.geometry.push_back(std::move(g));
        }
    }
    {
        if (count[Attributes] != nEdges) why = "attribute count";
        Cursor c(data[Attributes]);
        for (u64 i = 0; i < count[Attributes]; ++i) {
            EdgeAttributes a;
            const u32 g = c.u();
            a.gauges = {u16(g & 0xFFFF), u16(g >> 16)};
            a.electrification = str(c.u()), a.signalling = str(c.u());
            const u32 d = c.u();
            if (d > 2) why = "direction";
            a.allowed = AllowedDirection(d);
            a.maxSpeed = c.f(), a.axleLoad = c.f(), a.maxHeight = c.f(), a.maxWidth = c.f();
            a.track = c.u(), a.main = c.u() != 0;
            s.attributes.push_back(std::move(a));
        }
    }
    {
        Cursor c(data[Ports]);
        for (u64 i = 0; i < count[Ports]; ++i) {
            NamedPort p;
            p.id = addr(c.u()), p.port = PortHandle(idx(c.u(), nPorts, "port"));
            const u32 j = c.u();
            p.joined = j == Handle<void>::kInvalid ? PortHandle() : PortHandle(idx(j, nPorts, "port"));
            s.ports.push_back(std::move(p));
        }
    }
    auto offsetOn = [&](u32 e, double off) {
        if (e < nEdges && !(off >= -1e-9 && off <= s.topology.edge(EdgeHandle(e)).length + 1e-9)) why = "offset off its edge";
    };
    {
        Cursor c(data[Signals]);
        for (u64 i = 0; i < count[Signals]; ++i) {
            SignalDef x;
            x.id = addr(c.u());
            const u32 e = idx(c.u(), nEdges, "edge"), d = c.u();
            if (d > 1) why = "direction";
            x.facing = Direction(d), x.kind = str(c.u()), x.aspects = u8(c.u());
            x.track = str(c.u());
            x.at = {EdgeHandle(e), c.f()};
            offsetOn(e, x.at.offset);
            s.signals.push_back(std::move(x));
        }
    }
    {
        Cursor c(data[Parts]);
        for (u64 i = 0; i < count[Parts]; ++i) {
            Part p;
            p.id = addr(c.u()), p.uuid = str(c.u()), p.package = addr(c.u()), p.section = c.u() != 0, p.frame = idx(c.u(), count[Frames], "frame");
            p.firstEdge = c.u(), p.edgeCount = c.u();
            if (u64(p.firstEdge) + p.edgeCount > nEdges) why = "part edges";
            for (Completeness& x : p.completeness) {
                const u8 v = c.b();
                if (v > 3) why = "completeness";
                x = Completeness(v);
            }
            c.skip(12 - p.completeness.size());
            s.parts.push_back(std::move(p));
        }
    }
    {
        Cursor c(data[Signs]);
        for (u64 i = 0; i < count[Signs]; ++i) {
            SignDef x;
            x.id = addr(c.u());
            const u32 e = idx(c.u(), nEdges, "edge"), d = c.u();
            if (d > 1) why = "direction";
            x.facing = Direction(d), x.kind = str(c.u()), x.text = str(c.u());
            c.u();
            x.at = {EdgeHandle(e), c.f()};
            offsetOn(e, x.at.offset);
            s.signs.push_back(std::move(x));
        }
    }
    {
        Cursor c(data[Objects]);
        for (u64 i = 0; i < count[Objects]; ++i) {
            ObjectDef x;
            x.id = addr(c.u());
            const u32 e = idx(c.u(), nEdges, "edge"), d = c.u();
            if (d > 1) why = "direction";
            x.facing = Direction(d), x.file = str(c.u()), x.part = idx(c.u(), count[Parts], "part"), x.signal = c.u(), x.platform = c.u();
            if (x.signal != 0xFFFFFFFFu) idx(x.signal, count[Signals], "signal");
            if (x.platform != 0xFFFFFFFFu) idx(x.platform, count[Platforms], "platform");
            c.u();
            x.at = {EdgeHandle(e), c.f()};
            x.x = c.f(), x.y = c.f(), x.yaw = c.f(), x.to = c.f(), x.every = c.f();
            offsetOn(e, x.at.offset), offsetOn(e, x.to);
            s.objects.push_back(std::move(x));
        }
    }
    {
        Cursor c(data[Neutrals]);
        for (u64 i = 0; i < count[Neutrals]; ++i) {
            NeutralSectionDef x;
            x.id = addr(c.u()), x.edge = EdgeHandle(idx(c.u(), nEdges, "edge")), x.from = c.f(), x.to = c.f();
            offsetOn(x.edge.index(), x.from), offsetOn(x.edge.index(), x.to);
            s.neutralSections.push_back(std::move(x));
        }
    }
    {
        Cursor c(data[Platforms]);
        for (u64 i = 0; i < count[Platforms]; ++i) {
            PlatformDef x;
            x.id = addr(c.u()), x.edge = EdgeHandle(idx(c.u(), nEdges, "edge"));
            const i32 side = i32(c.u());
            if (side < -1 || side > 1) why = "platform side";
            x.side = i8(side), x.part = idx(c.u(), count[Parts], "part"), x.screenDoors = c.u() != 0, x.number = c.u(), x.from = c.f(), x.to = c.f();
            offsetOn(x.edge.index(), x.from), offsetOn(x.edge.index(), x.to);
            s.platforms.push_back(std::move(x));
        }
    }
    {
        std::vector<EdgeHandle> be;
        Cursor ce(data[BlockEdges]);
        for (u64 i = 0; i < count[BlockEdges]; ++i) be.emplace_back(idx(ce.u(), nEdges, "edge"));
        Cursor c(data[Blocks]);
        for (u64 i = 0; i < count[Blocks]; ++i) {
            BlockDef x;
            x.id = addr(c.u());
            const u32 f = c.u(), n = c.u();
            if (u64(f) + n > be.size()) {
                why = "block range";
                break;
            }
            x.edges.assign(be.begin() + f, be.begin() + f + n);
            s.blocks.push_back(std::move(x));
        }
    }
    {
        std::vector<Step> steps;
        Cursor cs(data[RouteSteps]);
        for (u64 i = 0; i < count[RouteSteps]; ++i) {
            const u32 e = idx(cs.u(), nEdges, "edge"), d = cs.u();
            if (d > 1) why = "direction";
            steps.push_back({EdgeHandle(e), Direction(d)});
        }
        std::vector<SwitchCond> sws;
        Cursor cw(data[RouteSwitches]);
        for (u64 i = 0; i < count[RouteSwitches]; ++i) {
            const u32 sw = idx(cw.u(), nSw, "switch"), st = cw.u();
            if (sw < nSw && st >= s.topology.switchStates(SwitchHandle(sw))) why = "route switch state";
            sws.push_back({SwitchHandle(sw), u8(st)});
        }
        Cursor c(data[Routes]);
        for (u64 i = 0; i < count[Routes]; ++i) {
            RouteDef x;
            x.id = addr(c.u()), x.entry = idx(c.u(), count[Signals], "signal");
            const u32 exit = c.u();
            if (exit != Handle<void>::kInvalid) x.exit = idx(exit, count[Signals], "signal");
            const u32 sf = c.u(), sn = c.u(), wf = c.u(), wn = c.u();
            if (u64(sf) + sn > steps.size() || u64(wf) + wn > sws.size() || sn == 0) {
                why = "route ranges";
                break;
            }
            x.path.assign(steps.begin() + sf, steps.begin() + sf + sn);
            x.switches.assign(sws.begin() + wf, sws.begin() + wf + wn);
            s.routes.push_back(std::move(x));
        }
    }
    {
        if (count[EdgeParts] != nEdges) why = "edge part count";
        Cursor c(data[EdgeParts]);
        for (u64 i = 0; i < count[EdgeParts]; ++i) s.edgePart.push_back(idx(c.u(), count[Parts], "part"));
    }
    {
        std::vector<LRSInterval> iv;
        Cursor ci(data[LrsIntervals]);
        for (u64 i = 0; i < count[LrsIntervals]; ++i) {
            LRSInterval x;
            x.edge = EdgeHandle(idx(ci.u(), nEdges, "edge")), x.track = str(ci.u()), x.lo = ci.f(), x.hi = ci.f(), x.c0 = ci.f(), x.c1 = ci.f();
            offsetOn(x.edge.index(), x.lo), offsetOn(x.edge.index(), x.hi);
            iv.push_back(std::move(x));
        }
        std::vector<LRSEquation> eq;
        Cursor cq(data[LrsEquations]);
        for (u64 i = 0; i < count[LrsEquations]; ++i) {
            LRSEquation x;
            x.at.edge = EdgeHandle(idx(cq.u(), nEdges, "edge"));
            cq.u();
            x.at.offset = cq.f(), x.before = cq.f(), x.after = cq.f();
            offsetOn(x.at.edge.index(), x.at.offset);
            eq.push_back(x);
        }
        Cursor c(data[LrsRefs]);
        for (u64 i = 0; i < count[LrsRefs]; ++i) {
            const Address line = addr(c.u());
            const std::string id = str(c.u()), unit = str(c.u());
            const u32 f = c.u(), n = c.u(), qf = c.u(), qn = c.u();
            if (u64(f) + n > iv.size() || u64(qf) + qn > eq.size()) {
                why = "reference ranges";
                break;
            }
            const u32 r = s.lrs.addReference(line, id, unit);
            for (u32 k = 0; k < n; ++k) s.lrs.addInterval(r, iv[f + k]);
            for (u32 k = 0; k < qn; ++k) s.lrs.addEquation(r, eq[qf + k]);
        }
        s.lrs.seal();
    }
    if (!why.empty()) return bad(why);
    s.finish();
    s.infraHash = infra;
    return s;
}
} // namespace

u64 localeHash(const content::PackageSet& set) {
    u64 h = fnv1a("");
    for (const content::LoadedPackage& p : set.packages)
        for (const std::string& f : p.files)
            if (f.starts_with("lang/"))
                if (const auto t = p.source->read(f)) h = fnv1a(*t, fnv1a(p.manifest.id.str() + "/" + f, h));
    return h;
}

u64 assetHash(const content::PackageSet& set) {
    u64 h = fnv1a("");
    for (const content::LoadedPackage& p : set.packages)
        for (const std::string& f : p.files)
            if (f.starts_with("assets/"))
                if (const auto t = p.source->read(f)) h = fnv1a(*t, fnv1a(p.manifest.id.str() + "/" + f, h));
    return h;
}

u64 inputHash(const content::PackageSet& set, const CompileOptions& options) {
    u64 h = compilerHash();
    for (const content::LoadedPackage& p : set.packages) {
        if (p.manifest.type == "localization") continue; // names only (§6.4)
        h = fnv1a(p.manifest.id.str(), h);
        for (const std::string& f : p.files) {
            if (f.starts_with("lang/") || f.starts_with("assets/")) continue;
            const auto t = p.source->read(f);
            h = fnv1a(f, h);
            h = fnv1a(t ? *t : std::string("\x01unreadable"), h);
        }
    }
    for (const auto& [r, pkg] : options.select) h = fnv1a("select " + r.str() + " " + pkg.str(), h);
    for (const Address& s : options.scenarios) h = fnv1a("scenario " + s.str(), h);
    return h;
}

CompileResult compileCached(const content::PackageSet& set, const content::MacroNetwork& macro, const CompileOptions& options,
                            const std::filesystem::path& dir, bool* fromCache) {
    namespace fs = std::filesystem;
    const fs::path file = dir / (hex64(inputHash(set, options)) + ".otscache");
    if (fromCache) *fromCache = false;
    fs::path notes = file;
    notes.replace_extension(".warnings.txt"); // the compile's warnings, one per line, given back on a hit
    {
        if (const auto read = readBinaryFile(file)) {
            const std::string& bytes = *read;
            if (auto s = readCache(bytes)) {
                if (fromCache) *fromCache = true;
                CompileResult r;
                r.snapshot = std::move(*s);
                std::ifstream w(notes, std::ios::binary);
                for (std::string line; std::getline(w, line);)
                    if (!line.empty()) r.report.warnings.push_back(std::move(line));
                return r;
            }
        }
    }
    CompileResult r = compile(set, macro, options);
    if (!r.snapshot) return r;
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::mt19937_64 rng(std::random_device{}());
    const fs::path tmp = dir / std::format("{}.{:x}.tmp", file.filename().string(), rng());
    {
        std::ofstream out(tmp, std::ios::binary);
        const std::string bytes = writeCache(*r.snapshot);
        out.write(bytes.data(), std::streamsize(bytes.size()));
        if (!out) {
            r.report.warnings.push_back(std::format("cannot write {}", tmp.string()));
            return r;
        }
    }
    // the warnings first, so a cache file is never there without them
    {
        std::string text;
        for (const std::string& w : r.report.warnings) {
            std::string one = w;
            std::ranges::replace(one, '\n', ' ');
            text += one + "\n";
        }
        const fs::path notesTmp = fs::path(tmp).replace_extension(".warnings.tmp");
        std::ofstream out(notesTmp, std::ios::binary);
        out.write(text.data(), std::streamsize(text.size()));
        out.close();
        fs::rename(notesTmp, notes, ec);
        if (ec) fs::remove(notesTmp, ec);
    }
    fs::rename(tmp, file, ec);
    if (ec) fs::remove(tmp, ec), r.report.warnings.push_back(std::format("cannot write {}", file.string()));
    return r;
}

} // namespace ots::rail
