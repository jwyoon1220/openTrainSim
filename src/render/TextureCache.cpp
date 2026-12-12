#include "render/TextureCache.hpp"
#include "util/Text.hpp"
#include "util/IOThread.hpp"
#include "phx/profile/Profiler.hpp"

#include "phx/executive/ObjectManager.hpp"

#include "phx/core/Log.hpp"
#include "util/Platform.hpp"
#include "phx/gpu/VulkanContext.hpp"

#include <stb_image.h>
#include <tinyexr.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

namespace ots {

namespace {

// ---------------------------------------------------------------- on-disk texture cache
// One file per (source file, size, mtime, colour key, settings). The source's size and mtime
// are part of the key, so editing a texture simply misses; stale files are never read.
constexpr char kTexMagic[8] = {'O', 'T', 'S', 'T', 'E', 'X', '0', '1'};

u64 fnv1a(const void* data, std::size_t n, u64 h = 0xcbf29ce484222325ull) {
    const auto* p = static_cast<const u8*>(data);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

std::filesystem::path textureCacheFile(const std::string& path, bool colorKey, u8 r, u8 g, u8 b, const TextureSettings& s, f32 hdrScale = 0.0f) {
    std::error_code ec;
    const std::filesystem::path src(path);
    const auto size = std::filesystem::file_size(src, ec);
    if (ec) return {};
    const auto mtime = std::filesystem::last_write_time(src, ec).time_since_epoch().count();
    if (ec) return {};
    u64 h = fnv1a(path.data(), path.size());
    const u64 sz = u64(size);
    const i64 mt = i64(mtime);
    h = fnv1a(&sz, sizeof(sz), h);
    h = fnv1a(&mt, sizeof(mt), h);
    const u8 key[8] = {u8(colorKey), r, g, b, u8(s.compress), u8(s.mipmaps), 0, 0};
    h = fnv1a(key, sizeof(key), h);
    h = fnv1a(&s.maxSize, sizeof(s.maxSize), h);
    if (hdrScale != 0.0f) h = fnv1a(&hdrScale, sizeof(hdrScale), h);
    static const std::filesystem::path dir = userCacheDir() / "textures" / "v1";
    return dir / std::format("{:02x}", u32(h & 0xFF)) / std::format("{:016x}.tex", h);
}

struct TexHeader {
    char magic[8];
    u32 format, width, height, levels;
    u64 dataBytes, raw;
    u8 hasAlpha, translucent, pad[6];
};

bool parseCachedTexture(std::string_view bytes, phx::tex::PreparedTexture& tex, std::size_t& raw) {
    MemoryStreamBuffer buffer(bytes);
    std::istream f(&buffer);
    TexHeader h{};
    if (!f.read(reinterpret_cast<char*>(&h), sizeof(h)) || std::memcmp(h.magic, kTexMagic, 8) != 0) return false;
    if (h.levels > 32 || h.dataBytes > (u64(1) << 31)) return false;
    tex.format = VkFormat(h.format);
    tex.width = h.width;
    tex.height = h.height;
    tex.levels.resize(h.levels);
    tex.data.resize(std::size_t(h.dataBytes));
    if (!f.read(reinterpret_cast<char*>(tex.levels.data()), std::streamsize(h.levels * sizeof(phx::tex::MipLevel)))) return false;
    if (!f.read(reinterpret_cast<char*>(tex.data.data()), std::streamsize(h.dataBytes))) return false;
    for (const phx::tex::MipLevel& l : tex.levels)
        if (u64(l.offset) + l.size > h.dataBytes) return false;
    tex.hasAlpha = h.hasAlpha;
    tex.translucent = h.translucent;
    raw = std::size_t(h.raw);
    return true;
}

std::string serializeTexture(const phx::tex::PreparedTexture& tex, std::size_t raw) {
    TexHeader h{};
    std::memcpy(h.magic, kTexMagic, 8);
    h.format = u32(tex.format);
    h.width = tex.width;
    h.height = tex.height;
    h.levels = u32(tex.levels.size());
    h.dataBytes = tex.data.size();
    h.raw = raw;
    h.hasAlpha = tex.hasAlpha;
    h.translucent = tex.translucent;
    std::string out;
    out.reserve(sizeof h + tex.levels.size() * sizeof(phx::tex::MipLevel) + tex.data.size());
    out.append(reinterpret_cast<const char*>(&h), sizeof h);
    out.append(reinterpret_cast<const char*>(tex.levels.data()), tex.levels.size() * sizeof(phx::tex::MipLevel));
    out.append(reinterpret_cast<const char*>(tex.data.data()), tex.data.size());
    return out;
}

} // namespace

TextureCache::TextureCache(phx::VulkanContext& ctx, phx::Bindless& bindless, phx::UploadQueue& upload, ThreadPool& pool, TextureSettings s)
    : ctx_(ctx), bindless_(bindless), upload_(upload), pool_(pool), settings_(s) {}

TextureCache::~TextureCache() {
    ioThread().cancel(this); // (its decodes: the renderer waits for the workers)
    for (Entry& e : entries_) destroy(e);
}

void TextureCache::destroy(Entry& e) {
    if (e.slotRepeat) bindless_.freeSampled(e.slotRepeat);
    if (e.slotClamp) bindless_.freeSampled(e.slotClamp);
    e.slotRepeat = e.slotClamp = 0;
    if (e.image.image) {
        residentBytes_ -= e.bytes;
        rawBytes_ -= e.raw;
        --residentCount_;
        phx::destroyImage(ctx_, e.image); // caller guarantees the GPU is done with it
    }
    e.state = State::Free;
}

TextureId TextureCache::acquireRaw(const std::string& path, u32 maxSize, f32 hdrScale, JobPriority priority) {
    const std::string key = std::format("{}|raw{},{}", path, maxSize, hdrScale);
    if (auto it = index_.find(key); it != index_.end()) {
        ++entries_[it->second].refs;
        prioritize(it->second, priority);
        return it->second;
    }
    // reuse acquire()'s bookkeeping, then mark the entry raw before its job runs
    pendingRaw_ = {maxSize, hdrScale, key};
    const TextureId id = acquire(path, false, 0, 0, 0, priority);
    pendingRaw_ = {};
    return id;
}

// Decodes a texture (or reads it from the disk cache), writing the cache when it was decoded.
bool TextureCache::decodeTexture(const std::string& path, bool colorKey, u8 r, u8 g, u8 b, const TextureSettings& s, bool raw, f32 hdrScale,
                                 phx::tex::PreparedTexture& out, std::size_t& raw_, bool tryCache) {
    bool ok = false;
        const std::filesystem::path cacheFile =
            s.diskCache ? textureCacheFile(path, colorKey, r, g, b, s, raw ? hdrScale : 0.0f) : std::filesystem::path{};
        if (tryCache && !cacheFile.empty())
            if (const auto bytes = readBinaryFile(cacheFile); bytes && parseCachedTexture(*bytes, out, raw_)) return true;
        int w = 0, h = 0, n = 0;
        if (raw && path.size() > 4 && (path.ends_with(".exr") || path.ends_with(".EXR"))) {
            float* hdr = nullptr;
            const char* err = nullptr;
            if (LoadEXR(&hdr, &w, &h, path.c_str(), &err) == TINYEXR_SUCCESS && w > 0 && h > 0) {
                const std::size_t count = std::size_t(w) * std::size_t(h);
                std::vector<u8> rgba(count * 4);
                const float inv = 1.0f / hdrScale;
                for (std::size_t i = 0; i < count; ++i) {
                    for (int c = 0; c < 3; ++c) {
                        const float v = std::clamp(hdr[i * 4 + c] * inv, 0.0f, 1.0f);
                        rgba[i * 4 + c] = u8(std::lround(std::sqrt(std::sqrt(v)) * 255.0f));
                    }
                    rgba[i * 4 + 3] = 255;
                }
                std::free(hdr);
                phx::tex::PrepareOptions opt;
                opt.maxSize = s.maxSize;
                opt.compression = phx::tex::Compression::None;
                opt.mipmaps = true;
                raw_ = count * 4 * 4 / 3;
                out = phx::tex::prepare(rgba, u32(w), u32(h), opt);
                ok = true;
                if (!cacheFile.empty()) ioThread().write(cacheFile, serializeTexture(out, raw_));
            } else if (err) {
                phx::log::warn("EXR {}: {}", path, err);
                FreeEXRErrorMessage(err);
            }
            return ok;
        }
        unsigned char* px = stbi_load(path.c_str(), &w, &h, &n, 4);
        if (px && w > 0 && h > 0) {
            std::vector<u8> rgba(px, px + std::size_t(w) * std::size_t(h) * 4);
            stbi_image_free(px);
            if (colorKey) {
                for (std::size_t i = 0; i < rgba.size(); i += 4)
                    if (rgba[i] == r && rgba[i + 1] == g && rgba[i + 2] == b) rgba[i + 3] = 0;
            }
            bool hasAlpha, translucent;
            phx::tex::analyseAlpha(rgba.data(), u32(w), u32(h), hasAlpha, translucent);
            phx::tex::PrepareOptions opt;
            opt.maxSize = s.maxSize;
            opt.compression = s.compress ? phx::tex::Compression::BC : phx::tex::Compression::None;
            opt.mipmaps = s.mipmaps;
            opt.alphaTest = hasAlpha && !translucent;
            raw_ = std::size_t(w) * std::size_t(h) * 4 * 4 / 3;
            out = phx::tex::prepare(rgba, u32(w), u32(h), opt);
            ok = true;
            if (!cacheFile.empty()) ioThread().write(cacheFile, serializeTexture(out, raw_));
        } else if (px) {
            stbi_image_free(px);
        }
        return ok;
}

bool TextureCache::cook(const std::string& path, bool colorKey, u8 r, u8 g, u8 b, const TextureSettings& s) {
    const std::filesystem::path f = textureCacheFile(path, colorKey, r, g, b, s);
    std::error_code ec;
    if (!f.empty() && std::filesystem::exists(f, ec)) return true; // cooked already
    phx::tex::PreparedTexture t;
    std::size_t raw = 0;
    return decodeTexture(path, colorKey, r, g, b, s, false, 0.0f, t, raw);
}

TextureId TextureCache::acquireLinear(const std::string& path, JobPriority priority) {
    pendingLinear_ = true;
    const TextureId id = acquire(path, false, 0, 0, 0, priority);
    pendingLinear_ = false;
    return id;
}

void TextureCache::submitDecode(TextureId id, JobPriority priority) {
    Entry& e = entries_[id];
    TextureSettings s = settings_;
    const bool raw = e.rawMaxSize > 0;
    const f32 hdrScale = e.hdrScale;
    if (raw) {
        s.maxSize = e.rawMaxSize;
        s.compress = false;
        s.mipmaps = true;
    }
    const u32 gen = e.generation;
    e.job = {};
    // the disk cache on the I/O thread; a miss is decoded (and compressed) by a worker
    ioThread().post(this, priority, [this, id, gen, path = e.path, colorKey = e.colorKey, r = e.r, g = e.g, b = e.b, s, raw, hdrScale, priority] {
        if (s.diskCache)
            if (const auto bytes = readBinaryFile(textureCacheFile(path, colorKey, r, g, b, s, raw ? hdrScale : 0.0f))) {
                Done d{id, gen, false, {}, 0};
                if (parseCachedTexture(*bytes, d.tex, d.raw)) {
                    d.ok = true;
                    std::lock_guard lock(doneMutex_);
                    done_.push_back(std::move(d));
                    return;
                }
            }
        pool_.submit([this, id, gen, path, colorKey, r, g, b, s, raw, hdrScale] {
            Done d{id, gen, false, {}, 0};
            d.ok = decodeTexture(path, colorKey, r, g, b, s, raw, hdrScale, d.tex, d.raw, false);
            std::lock_guard lock(doneMutex_);
            done_.push_back(std::move(d));
        }, priority);
    });
}

// The texture without its first `levels` mip levels (the data of a level follows the one before).
void TextureCache::dropTopLevels(phx::tex::PreparedTexture& t, u32 levels) {
    if (levels == 0 || levels >= t.levels.size()) return;
    const u32 cut = t.levels[levels].offset;
    t.levels.erase(t.levels.begin(), t.levels.begin() + levels);
    for (phx::tex::MipLevel& l : t.levels) l.offset -= cut;
    t.width = t.levels[0].width, t.height = t.levels[0].height;
    t.data.erase(t.data.begin(), t.data.begin() + cut);
}

TextureId TextureCache::acquire(const std::string& path, bool colorKey, u8 r, u8 g, u8 b, JobPriority priority) {
    const std::string key = pendingRaw_.maxSize ? pendingRaw_.key : pendingLinear_ ? "linear|" + path : colorKey ? std::format("{}|{},{},{}", path, r, g, b) : path;
    auto it = index_.find(key);
    if (it != index_.end()) {
        ++entries_[it->second].refs;
        prioritize(it->second, priority);
        return it->second;
    }
    TextureId id;
    if (!free_.empty()) {
        id = free_.back();
        free_.pop_back();
    } else {
        id = TextureId(entries_.size());
        entries_.emplace_back();
    }
    Entry& e = entries_[id];
    const u32 gen = e.generation + 1;
    e = Entry{};
    e.generation = gen;
    e.key = key;
    e.path = path;
    e.colorKey = colorKey;
    e.r = r, e.g = g, e.b = b;
    e.rawMaxSize = pendingRaw_.maxSize;
    e.linear = pendingLinear_;
    e.hdrScale = pendingRaw_.hdrScale;
    e.refs = 1;
    e.state = State::Decoding;
    e.priority = priority;
    ++version_;
    index_.emplace(key, id);
    ++pendingCount_;
    submitDecode(id, priority);
    return id;
}

void TextureCache::prioritize(TextureId id, JobPriority priority) {
    if (id == kNone || id >= entries_.size()) return;
    Entry& e = entries_[id];
    if (e.state == State::Resident && e.skipped > 0 && !e.upgrading && priority <= JobPriority::Near) {
        e.upgrading = true; // its full chain: read again (the disk cache) and swapped in
        e.priority = priority;
        submitDecode(id, priority);
        return;
    }
    if (e.state != State::Decoding || !(priority < e.priority)) return;
    e.priority = priority;
    pool_.raise(e.job, priority);
}

void TextureCache::release(TextureId id) {
    if (id == kNone || id >= entries_.size()) return;
    Entry& e = entries_[id];
    if (e.refs == 0) return;
    if (--e.refs == 0) zeroRef_.push_back(id);
}

void TextureCache::update(std::chrono::steady_clock::time_point deadline) {
    PHX_PROFILE_SCOPE("TextureCache::update");
    {
        std::lock_guard lock(doneMutex_);
        for (Done& d : done_) waiting_.push_back(std::move(d));
        done_.clear();
    }
    // most urgent first: the upload budget goes to what is visible
    const auto texPriority = [&](const Done& d) { return entries_[d.id].priority; };
    if (!std::ranges::is_sorted(waiting_, {}, texPriority)) std::ranges::stable_sort(waiting_, {}, texPriority);
    std::size_t keep = 0;
    bool uploaded = false;
    for (std::size_t i = 0; i < waiting_.size(); ++i) {
        if (uploaded && std::chrono::steady_clock::now() > deadline) { // out of time: the rest next frame
            for (; i < waiting_.size(); ++i, ++keep)
                if (keep != i) waiting_[keep] = std::move(waiting_[i]);
            break;
        }
        Done& d = waiting_[i];
        Entry& e = entries_[d.id];
        const bool upgrade = e.state == State::Resident && e.upgrading;
        if (e.generation != d.generation || !(e.state == State::Decoding || upgrade)) continue; // stale
        if (upgrade && !d.ok) {
            e.upgrading = false, e.job = {};
            continue;
        }
        if (!d.ok) {
            phx::log::warn("Texture unreadable: {}", e.path);
            e.state = State::Failed;
            ++version_;
            e.job = {};
            --pendingCount_;
            continue;
        }
        if (!upload_.canFit(d.tex.data.size())) {
            if (keep != i) waiting_[keep] = std::move(d); // self-move would empty the texels
            ++keep;
            continue;
        }
        // colour textures are sampled as sRGB (linear light in the shaders); data and the raw sky
        // maps as stored
        if (!e.linear && e.rawMaxSize == 0) {
            switch (d.tex.format) {
            case VK_FORMAT_R8G8B8A8_UNORM: d.tex.format = VK_FORMAT_R8G8B8A8_SRGB; break;
            case VK_FORMAT_BC1_RGB_UNORM_BLOCK: d.tex.format = VK_FORMAT_BC1_RGB_SRGB_BLOCK; break;
            case VK_FORMAT_BC3_UNORM_BLOCK: d.tex.format = VK_FORMAT_BC3_SRGB_BLOCK; break;
            case VK_FORMAT_BC7_UNORM_BLOCK: d.tex.format = VK_FORMAT_BC7_SRGB_BLOCK; break;
            default: break;
            }
        }
        // streaming: wanted only for something far, so the top levels can wait
        u32 skip = 0;
        if (!upgrade && settings_.streaming && e.rawMaxSize == 0 && e.priority > JobPriority::Near && d.tex.levels.size() > settings_.streamSkip + 2 &&
            std::max(d.tex.width, d.tex.height) >= 512)
            skip = settings_.streamSkip;
        if (skip) dropTopLevels(d.tex, skip);
        PHX_PROFILE_SCOPE("TextureCache::upload");
        phx::Image image = phx::createTextureImage(ctx_, d.tex);
        if (!upload_.uploadImage(image.image, d.tex)) {
            phx::destroyImage(ctx_, image);
            if (keep != i) waiting_[keep] = std::move(d); // self-move would empty the texels
            ++keep;
            continue;
        }
        if (upgrade) { // the partial image retires (frames in flight may sample it), new slots
            zombies_.push_back({e.image, 4u, e.bytes, e.raw});
            if (e.slotRepeat) bindless_.freeSampled(e.slotRepeat);
            if (e.slotClamp) bindless_.freeSampled(e.slotClamp);
            e.slotRepeat = e.slotClamp = 0;
            e.upgrading = false;
            --partialCount_, ++upgrades_;
            ++pendingCount_; // (balanced below)
        }
        uploaded = true;
        e.image = image;
        e.skipped = skip;
        if (skip) ++partialCount_;
        e.hasAlpha = d.tex.hasAlpha;
        e.translucent = d.tex.translucent;
        e.bytes = d.tex.data.size();
        e.raw = d.raw;
        e.state = State::Resident;
        ++version_;
        e.job = {};
        residentBytes_ += e.bytes;
        rawBytes_ += e.raw;
        ++residentCount_;
        --pendingCount_;
    }
    waiting_.resize(keep);

    // Unreferenced textures: slots go back to Bindless (which delays their reuse) and the
    // image is destroyed once the frames in flight can no longer sample it.
    PHX_PROFILE_SCOPE("TextureCache::release");
    for (TextureId id : zeroRef_) {
        Entry& e = entries_[id];
        if (e.refs != 0 || e.state == State::Free) continue; // re-acquired meanwhile
        if (e.state == State::Decoding) {
            --pendingCount_; // its result will be stale
            pool_.cancel(e.job);
        }
        e.job = {};
        if (e.skipped) --partialCount_;
        e.skipped = 0, e.upgrading = false;
        index_.erase(e.key);
        if (e.slotRepeat) bindless_.freeSampled(e.slotRepeat);
        if (e.slotClamp) bindless_.freeSampled(e.slotClamp);
        e.slotRepeat = e.slotClamp = 0;
        if (e.image.image) zombies_.push_back({e.image, 4u, e.bytes, e.raw});
        e.image = {};
        ++e.generation;
        e.state = State::Free;
        ++version_;
        free_.push_back(id);
    }
    zeroRef_.clear();
    for (std::size_t i = 0; i < zombies_.size();) {
        if (zombies_[i].frames-- == 0) {
            residentBytes_ -= zombies_[i].bytes;
            rawBytes_ -= zombies_[i].raw;
            --residentCount_;
            phx::destroyImage(ctx_, zombies_[i].image);
            zombies_[i] = zombies_.back();
            zombies_.pop_back();
        } else {
            ++i;
        }
    }
}

std::size_t TextureCache::pendingCount(JobPriority upTo) const {
    return std::size_t(std::ranges::count_if(entries_, [&](const Entry& e) { return e.state == State::Decoding && e.priority <= upTo; }));
}

bool TextureCache::settled(TextureId id) const {
    if (id == kNone) return true;
    const State s = entries_[id].state;
    return s == State::Resident || s == State::Failed;
}

u32 TextureCache::slot(TextureId id, bool clamp) {
    if (id == kNone) return 0;
    Entry& e = entries_[id];
    if (e.state != State::Resident) return 0;
    u32& s = clamp ? e.slotClamp : e.slotRepeat;
    if (!s) {
        s = bindless_.allocateSampled();
        if (clamp) bindless_.setMaterialClamped(s, e.image.view);
        else bindless_.setMaterial(s, e.image.view);
    }
    return s;
}

// ------------------------------------------------------------------ materials

namespace {
std::string materialKey(const Material& m) {
    return std::format("{}|{:08x}|{:06x}|{}{}{}{}|{}|{}|{}|{}|{}|{:.3f}|{:.3f}|{:.3f}|{:.3f}", m.texture, m.color, m.emissive, int(m.colorKey), int(m.keyR),
                       int(m.keyG), int(m.keyB), int(m.blend), int(m.wrap), m.glowHalfDistance, m.normalTexture, m.ormTexture, m.roughness, m.metallic,
                       m.normalScale, m.emissiveStrength);
}
} // namespace

void MaterialTable::prioritize(MaterialId id, JobPriority priority) {
    if (id >= entries_.size()) return;
    const Entry& e = entries_[id];
    textures_.prioritize(e.texture, priority);
    textures_.prioritize(e.normal, priority);
    textures_.prioritize(e.orm, priority);
}

MaterialId MaterialTable::acquire(const Material& m, JobPriority priority) {
    const std::string key = materialKey(m);
    auto it = index_.find(key);
    if (it != index_.end()) {
        ++entries_[it->second].refs;
        textures_.prioritize(entries_[it->second].texture, priority);
        return it->second;
    }
    MaterialId id;
    if (!free_.empty()) {
        id = free_.back();
        free_.pop_back();
    } else {
        id = MaterialId(entries_.size());
        entries_.emplace_back();
    }
    Entry& e = entries_[id];
    ++version_;
    counters_.created.fetch_add(1, std::memory_order_relaxed);
    e.m = m;
    e.refs = 1;
    e.texture = m.texture.empty() ? kNone : textures_.acquire(m.texture, m.colorKey, m.keyR, m.keyG, m.keyB, priority);
    e.normal = m.normalTexture.empty() ? kNone : textures_.acquireLinear(m.normalTexture, priority);
    e.orm = m.ormTexture.empty() ? kNone : textures_.acquireLinear(m.ormTexture, priority);
    index_.emplace(key, id);
    return id;
}

MaterialTable::MaterialTable(TextureCache& textures) : textures_(textures), counters_(phx::executive::ObjectManager::get().counters(PHX_KIND_MATERIAL)) {
    phx::executive::ObjectManager::get().registerType(PHX_KIND_MATERIAL, "Material", "graphics");
}

HMaterial MaterialTable::handle(MaterialId id) const {
    if (id == kNone || id >= entries_.size() || entries_[id].refs == 0) return HMaterial{PHX_HANDLE_INVALID};
    // index + 1: handle index 0 is reserved
    return HMaterial{phxHandleMake(id + 1, entries_[id].generation, PHX_KIND_MATERIAL)};
}

MaterialId MaterialTable::idOf(HMaterial material) const {
    const PhxHandle h = material.value;
    const u32 index = phxHandleIndex(h);
    if (!phxHandleIsWellFormed(h) || phxHandleKind(h) != PHX_KIND_MATERIAL || index == 0 || index - 1 >= entries_.size() ||
        entries_[index - 1].generation != phxHandleGeneration(h) || entries_[index - 1].refs == 0)
        return kNone;
    return index - 1;
}

void MaterialTable::advanceFrame() {
    ++frame_;
    std::erase_if(retired_, [&](const auto& r) {
        if (frame_ - r.second < kRetireFrames) return false;
        free_.push_back(r.first);
        return true;
    });
}

bool MaterialTable::release(HMaterial material) {
    const PhxHandle h = material.value;
    const u32 index = phxHandleIndex(h);
    if (!phxHandleIsWellFormed(h) || phxHandleKind(h) != PHX_KIND_MATERIAL || index == 0 || index - 1 >= entries_.size() ||
        entries_[index - 1].generation != phxHandleGeneration(h) || entries_[index - 1].refs == 0) {
        counters_.staleAccesses.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const MaterialId id = index - 1;
    Entry& e = entries_[id];
    if (--e.refs != 0) return true;
    counters_.destroyed.fetch_add(1, std::memory_order_relaxed);
    if (++e.generation > PHX_HANDLE_GENERATION_MAX) e.generation = PHX_HANDLE_GENERATION_MAX; // (retire below)
    ++version_;
    textures_.release(e.texture);
    textures_.release(e.normal);
    textures_.release(e.orm);
    e.texture = e.normal = e.orm = kNone;
    const Material& m = e.m;
    index_.erase(materialKey(m));
    // reused only when no frame in flight can still read this slot of the GPU table; a slot whose
    // generation is used up is never reused
    if (e.generation < PHX_HANDLE_GENERATION_MAX) retired_.emplace_back(id, frame_);
    return true;
}

bool MaterialTable::ready(MaterialId id) const {
    const Entry& e = entries_[id];
    return textures_.settled(e.texture) && textures_.settled(e.normal) && textures_.settled(e.orm);
}

AlphaMode MaterialTable::mode(MaterialId id) const {
    const Entry& e = entries_[id];
    if (e.m.blend == MaterialBlend::Additive) return AlphaMode::Additive;
    if ((e.m.color >> 24) < 255) return AlphaMode::Blend;
    if (e.texture != kNone && textures_.settled(e.texture)) {
        if (textures_.translucent(e.texture)) return AlphaMode::Blend;
        if (textures_.hasAlpha(e.texture)) return AlphaMode::AlphaTest;
    }
    return AlphaMode::Opaque;
}

u32 MaterialTable::write(GPUMaterial* dst, u32 capacity) {
    const u32 n = std::min<u32>(capacity, u32(entries_.size()));
    for (u32 i = 0; i < n; ++i) {
        const Entry& e = entries_[i];
        GPUMaterial g{};
        g.color = e.m.color;
        g.emissive = (e.m.emissive & 0xFFFFFFu) | (u32(std::clamp(e.m.emissiveStrength * 16.0f, 0.0f, 255.0f)) << 24);
        if (e.refs && e.texture != kNone) {
            g.texture = textures_.slot(e.texture, e.m.wrap == WrapMode::Clamp);
            if (g.texture) g.flags |= kMatTextured;
        }
        if (e.refs && e.normal != kNone)
            if ((g.normal = textures_.slot(e.normal, false))) g.flags |= kMatNormalMap;
        if (e.refs && e.orm != kNone)
            if ((g.orm = textures_.slot(e.orm, false))) g.flags |= kMatOrmMap;
        // roughness: given, or the engine's guess for content without (openBVE): glass and other
        // see-through surfaces smooth, the rest matte
        const AlphaMode am = e.refs ? mode(i) : AlphaMode::Opaque;
        const f32 rough = e.m.roughness >= 0.0f ? e.m.roughness : am == AlphaMode::Blend ? 0.08f : 0.8f;
        auto unorm = [](f32 v) { return u32(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
        g.pbr = unorm(rough) | (unorm(e.m.metallic) << 8) | (unorm(e.m.normalScale / 4.0f) << 16);
        switch (e.refs ? mode(i) : AlphaMode::Opaque) {
        case AlphaMode::AlphaTest: g.flags |= kMatAlphaTest; break;
        case AlphaMode::Blend: g.flags |= kMatBlend; break;
        case AlphaMode::Additive: g.flags |= kMatAdditive | kMatBlend; break;
        default: break;
        }
        g.flags |= u32(e.m.glowHalfDistance) << kMatGlowShift;
        dst[i] = g;
    }
    return n;
}

} // namespace ots
