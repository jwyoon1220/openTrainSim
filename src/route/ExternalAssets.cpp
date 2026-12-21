#include "route/ExternalAssets.hpp"

#include "phx/core/Log.hpp"
#include "phx/core/PNG.hpp"
#include "phx/core/WAV.hpp"
#include "util/Image.hpp"
#include "util/Paths.hpp"
#include "util/Platform.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <vector>

namespace ots::assets {

namespace fs = std::filesystem;

namespace {

std::mutex gMutex;

// data/assets beside the working directory or the executable (empty: not downloaded).
const fs::path& root() {
    static const fs::path r = [] {
        if (std::getenv("OTS_NO_EXTERNAL_ASSETS")) return fs::path(); // (visual regression: the same pictures with or without them)
        for (const fs::path& d : {fs::path("data/assets"), executableDir() / "data/assets", executableDir() / "../data/assets"})
            if (std::error_code ec; fs::is_directory(d, ec)) return fs::absolute(d, ec);
        return fs::path();
    }();
    return r;
}

// R occlusion, G roughness, B metallic 0, from the set's AO (white if it has none) and roughness
// (raised to `roughMin` … 1: the sets are photographed close up, wet-looking from afar).
bool composeOrm(const fs::path& ao, const fs::path& rough, double roughMin, const fs::path& out) {
    const auto r = loadRgbImage(rough);
    if (!r) return false;
    std::optional<RGBImage> a;
    if (fileExists(ao)) a = loadRgbImage(ao);
    if (a && (a->width != r->width || a->height != r->height)) a.reset();
    std::vector<phx::u8> px(std::size_t(r->width) * r->height * 3);
    for (std::size_t i = 0; i < std::size_t(r->width) * r->height; ++i) {
        px[i * 3 + 0] = a ? a->pixels[i * 3] : 255;
        px[i * 3 + 1] = phx::u8(std::lround(roughMin * 255.0 + (1.0 - roughMin) * r->pixels[i * 3]));
        px[i * 3 + 2] = 0;
    }
    std::error_code ec;
    fs::create_directories(out.parent_path(), ec);
    return phx::writePngRgb(pathString(out), r->width, r->height, px.data());
}

// ---- synthesised sounds (44.1 kHz mono)

constexpr int kRate = 44100;

std::vector<int16_t> toPcm(const std::vector<float>& s) {
    float peak = 1e-6f;
    for (const float v : s) peak = std::max(peak, std::abs(v));
    std::vector<int16_t> out(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) out[i] = int16_t(std::lround(s[i] / peak * 0.7f * 32767.0f));
    return out;
}

// The closing warning: a bright two-tone chime, three times.
std::vector<float> chime() {
    std::vector<float> s(std::size_t(kRate * 1.9), 0.0f);
    const double tones[2] = {1318.5, 1046.5}; // E6, C6
    for (int rep = 0; rep < 3; ++rep)
        for (int k = 0; k < 2; ++k) {
            const double t0 = rep * 0.6 + k * 0.25;
            for (std::size_t i = std::size_t(t0 * kRate); i < s.size(); ++i) {
                const double t = double(i) / kRate - t0;
                if (t > 0.9) break;
                const double env = std::exp(-t * 5.0) * std::min(1.0, t * 400.0);
                const double w = 2.0 * std::numbers::pi * tones[k] * t;
                s[i] += float(env * (std::sin(w) + 0.35 * std::sin(2.0 * w) + 0.12 * std::sin(3.0 * w)));
            }
        }
    return s;
}

// A sliding door's drive: a motor whine that rises and falls with the door's speed over
// filtered rumble (the belt, the rollers), and the knock at the end of the travel.
std::vector<float> motor(double seconds) {
    std::vector<float> s(std::size_t(kRate * (seconds + 0.4)), 0.0f);
    uint32_t rng = 0x1234567u;
    float lp = 0.0f, lp2 = 0.0f;
    double phase = 0.0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const double t = double(i) / kRate;
        const double u = std::clamp(t / seconds, 0.0, 1.0);
        const double speed = std::sin(std::numbers::pi * u); // accelerate, cruise, brake
        rng = rng * 1664525u + 1013904223u;
        const float noise = float(rng >> 8) / float(1u << 24) - 0.5f;
        lp += 0.05f * (noise - lp), lp2 += 0.05f * (lp - lp2);
        phase += 2.0 * std::numbers::pi * (180.0 + 260.0 * speed) / kRate;
        float v = float(speed) * (0.5f * lp2 * 6.0f + 0.18f * float(std::sin(phase)) + 0.06f * float(std::sin(2.7 * phase)));
        if (t > seconds) { // the stop: a dull knock
            const double k = t - seconds;
            v += float(std::exp(-k * 30.0) * std::sin(2.0 * std::numbers::pi * 70.0 * k) * 0.9);
        }
        s[i] = v;
    }
    return s;
}

} // namespace

const TextureSet* texture(std::string_view id, double tile, double roughMin) {
    std::lock_guard lock(gMutex);
    static std::map<std::string, std::unique_ptr<TextureSet>, std::less<>> sets;
    const std::string key = std::format("{}@{:.3f}/{:.2f}", id, tile, roughMin);
    if (auto it = sets.find(key); it != sets.end()) return it->second.get();
    std::unique_ptr<TextureSet> t;
    if (!root().empty()) {
        const fs::path dir = root() / "textures" / std::string(id);
        const std::string stem = std::string(id) + "_1K-JPG_";
        if (fileExists(dir / (stem + "Color.jpg"))) {
            t = std::make_unique<TextureSet>();
            t->albedo = pathString(dir / (stem + "Color.jpg"));
            if (fileExists(dir / (stem + "NormalGL.jpg"))) t->normal = pathString(dir / (stem + "NormalGL.jpg"));
            const fs::path orm = userCacheDir() / "assets" / std::string(id) / std::format("orm-{:.2f}.png", roughMin);
            if (fileExists(orm) || composeOrm(dir / (stem + "AmbientOcclusion.jpg"), dir / (stem + "Roughness.jpg"), roughMin, orm)) t->orm = pathString(orm);
            t->tile = tile;
            phx::log::info("Assets: texture {} ({})", id, pathString(dir));
        }
    }
    return sets.emplace(key, std::move(t)).first->second.get();
}

std::vector<fs::path> ambienceClips(std::string_view category) {
    std::lock_guard lock(gMutex);
    std::vector<fs::path> out;
    if (root().empty()) return out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(root() / "sounds" / "ambience" / std::string(category), ec))
        if (e.path().extension() == ".wav") out.push_back(e.path());
    std::ranges::sort(out);
    return out;
}

fs::path sound(std::string_view which) {
    std::lock_guard lock(gMutex);
    // (the closing chime is an operator's: a world names its recording, world.json
    // "operator.screenDoors.chime"; the game's own is synthesised)
    if (!root().empty() && which != "psd-chime")
        if (const fs::path f = root() / "sounds" / (std::string(which) + ".wav"); fileExists(f)) return f;
    const fs::path f = userCacheDir() / "sounds" / "v1" / (std::string(which) + ".wav");
    if (fileExists(f)) return f;
    std::vector<float> s = which == "psd-chime" ? chime() : which == "psd-open" ? motor(2.0) : motor(2.4);
    std::error_code ec;
    fs::create_directories(f.parent_path(), ec);
    const std::vector<int16_t> pcm = toPcm(s);
    if (!phx::writeWav(f, pcm, kRate)) phx::log::warn("Assets: cannot write {}", pathString(f));
    return f;
}

} // namespace ots::assets
