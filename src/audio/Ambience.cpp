#include "audio/Ambience.hpp"

#include "bve/Route.hpp"
#include "phx/audio/AudioSystem.hpp"
#include "util/JSON.hpp"
#include "util/Paths.hpp"
#include "route/ExternalAssets.hpp"
#include "phx/core/Log.hpp"
#include "phx/core/WAV.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <string_view>

namespace ots {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr int kRate = 32000;
constexpr double kZoneBlend = 50.0; // m: a zone fades in over this at its ends
// levels, fitted (octave bands, loudness swings) to two long recordings of wind over a barley field
// and a reed bed (YouTube KKi2qiuZZWQ, YQUs3hT177w)
constexpr double kWindLow = 0.15, kWindRumble = 0.35, kGrass = 0.05, kLeaves = 0.12;

inline double smoothstep(double a, double b, double x) {
    const double t = std::clamp((x - a) / (b - a), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
inline float svfF(double hz, int fs) { return float(2.0 * std::sin(kPi * std::min(hz, 0.22 * fs) / fs)); }


Habitat parseHabitat(const JSON& j, Habitat h, std::string* warning) {
    if (const std::string t = j.str("type"); !t.empty() && !habitatPreset(t, h) && warning)
        *warning = std::format("type '{}' unknown (country, forest, field, town, water)", t);
    h.forest = std::clamp(j.num("forest", h.forest), 0.0, 1.0);
    h.grass = std::clamp(j.num("grass", h.grass), 0.0, 1.0);
    h.water = std::clamp(j.num("water", h.water), 0.0, 1.0);
    h.town = std::clamp(j.num("town", h.town), 0.0, 1.0);
    h.birds = std::clamp(j.num("birds", h.birds), 0.0, 3.0);
    return h;
}

Habitat mix(const Habitat& a, const Habitat& b, double w) {
    auto l = [w](double x, double y) { return x + (y - x) * w; };
    return {l(a.forest, b.forest), l(a.grass, b.grass), l(a.water, b.water), l(a.town, b.town), l(a.birds, b.birds)};
}

// How busy the birds are at an hour: the dawn chorus, the day, a little at dusk, hardly at night.
double birdHour(double h) {
    const double dawn = std::exp(-0.5 * std::pow((h - 5.6) / 0.9, 2.0));
    const double day = smoothstep(5.0, 7.0, h) * (1.0 - smoothstep(17.5, 19.5, h)) * 0.4;
    const double dusk = 0.35 * std::exp(-0.5 * std::pow((h - 18.8) / 0.6, 2.0));
    return std::max({dawn, day, dusk, 0.02});
}
// Crickets: from dusk to before dawn.
double insectHour(double h) { return std::max(smoothstep(18.5, 20.5, h), 1.0 - smoothstep(3.0, 4.5, h)); }
} // namespace

bool habitatPreset(std::string_view name, Habitat& h) {
    if (name == "country") return h = Habitat{}, true;
    if (name == "forest") return h = {.forest = 1.0, .grass = 0.2, .water = 0.0, .town = 0.0, .birds = 1.2}, true;
    if (name == "field") return h = {.forest = 0.1, .grass = 1.0, .water = 0.0, .town = 0.05, .birds = 0.7}, true;
    if (name == "town") return h = {.forest = 0.05, .grass = 0.1, .water = 0.0, .town = 1.0, .birds = 0.4}, true;
    if (name == "water") return h = {.forest = 0.1, .grass = 0.4, .water = 1.0, .town = 0.0, .birds = 0.8}, true;
    return false;
}

Habitat AmbienceMap::at(double x) const {
    Habitat h = base;
    for (const Zone& z : zones) {
        const double w = smoothstep(z.from - kZoneBlend, z.from, x) * (1.0 - smoothstep(z.to, z.to + kZoneBlend, x));
        if (w > 0.0) h = mix(h, z.habitat, w);
    }
    return h;
}

std::filesystem::path findAmbienceFile(const std::filesystem::path& routeFile) {
    std::string base = routeFile.stem().string();
    if (base.ends_with(".route") || base.ends_with(".world")) base.resize(base.size() - 6);
    return resolvePath(routeFile.parent_path(), base + ".ambience.json");
}

AmbienceMap loadAmbienceMap(const Route& route, std::string* warning) {
    AmbienceMap m;
    if (route.file.empty()) return m;
    const auto file = findAmbienceFile(route.file);
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return m;
    const auto parsed = JSON::parseFile(file);
    if (!parsed) {
        if (warning) *warning = std::format("{}: {}", file.filename().string(), parsed.error());
        return m;
    }
    const JSON& j = *parsed;
    m.base = parseHabitat(j["default"], m.base, warning);
    for (const JSON& z : j["zones"].items()) {
        AmbienceMap::Zone zone{.from = z.num("from", 0.0), .to = z.num("to", 0.0), .habitat = parseHabitat(z, m.base, warning)};
        if (zone.to > zone.from) m.zones.push_back(zone);
        else if (warning) *warning = std::format("zone {}-{}: \"to\" must be past \"from\"", zone.from, zone.to);
    }
    return m;
}

// ---- the synthesiser

AmbienceSynth::AmbienceSynth(int sampleRate, std::uint32_t seed) : fs_(sampleRate), rng_(seed | 1u) {
    // the birds about: each its own kind of song
    for (Bird& b : birds_) {
        b.baseHz = 2200.0 + 4200.0 * uniform();
        b.sweep = std::pow(2.0, (uniform() - 0.5) * 2.4);       // up or down, up to ±1.2 octaves
        b.syllable = 0.03 + 0.12 * uniform();
        b.gap = 0.02 + 0.10 * uniform();
        b.vibrato = uniform() < 0.35 ? 0.06 + 0.10 * uniform() : 0.0; // a trill
        b.syllables = 2 + int(7.0 * uniform());
        b.level = 0.15 + 0.85 * uniform() * uniform();          // (near and far)
        b.wait = 4.0 * uniform();
    }
    cricketHz_ = 3900.0 + 900.0 * uniform();
    cricketRate_ = 1.8 + 1.4 * uniform();
    in_ = target_;
}

float AmbienceSynth::noise() {
    rng_ ^= rng_ << 13, rng_ ^= rng_ >> 17, rng_ ^= rng_ << 5;
    return float(int32_t(rng_)) * (1.0f / 2147483648.0f);
}

void AmbienceSynth::newSong(Bird& b, double activity) {
    b.left = std::max(1, b.syllables + int(3.0 * (uniform() - 0.5)));
    b.t = 0.0, b.inGap = false;
    b.songLevel = 0.6 + 0.4 * uniform();
    // the next one: sooner the busier the birds (a few seconds at dawn, minutes at night)
    b.wait = (1.5 + 4.0 * uniform()) / std::max(activity, 0.02);
}

float AmbienceSynth::stepBird(Bird& b, double activity, double dt) {
    if (b.left <= 0) {
        b.wait -= dt;
        if (b.wait <= 0.0) {
            if (activity > 0.01) newSong(b, activity);
            else b.wait = 5.0;
        }
        return 0.0f;
    }
    b.t += dt;
    if (b.inGap) {
        if (b.t >= b.gap) b.t = 0.0, b.inGap = false;
        return 0.0f;
    }
    const double u = b.t / b.syllable;
    if (u >= 1.0) {
        b.t = 0.0, b.inGap = true;
        if (--b.left <= 0) newSong(b, activity), b.left = 0; // (the song is over; newSong set its wait)
        return 0.0f;
    }
    double hz = b.baseHz * std::pow(b.sweep, u - 0.5);
    if (b.vibrato > 0.0) hz *= 1.0 + b.vibrato * std::sin(2.0 * kPi * 45.0 * b.t);
    b.phase += hz * dt;
    b.phase -= std::floor(b.phase);
    const double env = std::pow(std::sin(kPi * u), 2.0);
    return float(env * b.level * b.songLevel * (std::sin(2.0 * kPi * b.phase) + 0.15 * std::sin(4.0 * kPi * b.phase)));
}

void AmbienceSynth::render(std::span<std::int16_t> out) {
    const double dt = 1.0 / fs_;
    const double k = 1.0 - std::exp(-dt / 0.6); // (inputs glide over ~½ s)
    const double kGust = std::sqrt(2.0 * dt / 2.5), kSlow = std::sqrt(2.0 * dt / 12.0);
    const float leafF = svfF(1800.0, fs_), rainF = svfF(5000.0, fs_), rainLowF = svfF(250.0, fs_);
    const float dropF = svfF(2100.0, fs_), waterF = svfF(420.0, fs_), townF = svfF(140.0, fs_);
    const double rustleLpK = 1.0 - std::exp(-2.0 * kPi * 7000.0 * dt), rustleHpK = 1.0 - std::exp(-2.0 * kPi * 200.0 * dt);
    const double leafDecay = std::exp(-dt / 0.025), dropDecay = std::exp(-dt / 0.0015);
    for (std::int16_t& o : out) {
        auto glide = [k](double& a, double b) { a += (b - a) * k; };
        glide(in_.wind, target_.wind), glide(in_.rain, target_.rain), glide(in_.snow, target_.snow), glide(in_.enclosed, target_.enclosed);
        glide(in_.habitat.forest, target_.habitat.forest), glide(in_.habitat.grass, target_.habitat.grass), glide(in_.habitat.water, target_.habitat.water);
        glide(in_.habitat.town, target_.habitat.town), glide(in_.habitat.birds, target_.habitat.birds), glide(in_.level, target_.level);
        in_.hour = target_.hour;
        const double open = 1.0 - std::clamp(in_.enclosed, 0.0, 1.0);
        if (open < 1e-4) {
            o = 0;
            continue;
        }
        const Habitat& hb = in_.habitat;
        const double hush = 1.0 - 0.6 * std::clamp(in_.snow, 0.0, 1.0); // (lying snow takes the rustle, the cold the creatures)

        // wind: its gusts (two Ornstein-Uhlenbeck processes, ~2.5 s and ~12 s), the speed they make
        gust_ += -gust_ * dt / 2.5 + kGust * double(noise()) * 1.73;
        gustSlow_ += -gustSlow_ * dt / 12.0 + kSlow * double(noise()) * 1.73;
        // (fitted to recordings of wind over a barley field: its loudness swings ~3 dB (SD), mostly
        // in slow swells of several seconds, not in sharp gusts)
        const double u = std::max(0.0, in_.wind * (1.0 + 0.15 * gust_ + 0.25 * gustSlow_));
        const double s = std::pow(u / 8.0, 1.5); // how hard it moves leaves and grass
        // the wind itself: a low whoosh whose pitch rises and falls with the gusts (mostly below
        // ~400 Hz: a broad high hiss is no wind, it is air let out of a brake pipe)
        windLow_.step(noise(), svfF(80.0 + 10.0 * u, fs_), 0.7f);
        windMid_.step(noise(), svfF(35.0 + 4.0 * u, fs_), 1.2f);
        const double air = std::pow(u / 10.0, 2.0);
        double sig = air * (kWindLow * windLow_.band + kWindRumble * windMid_.band);
        // the overhead wires singing (Aeolian tones: f = 0.2·U/d) once it blows hard
        double wires = 0.0;
        if (const double sing = smoothstep(6.0, 14.0, u); sing > 0.0) {
            constexpr double d[3]{0.012, 0.006, 0.0035}; // contact wire, messenger, droppers (m)
            for (int w = 0; w < 3; ++w) {
                wireBand_[w].step(noise(), svfF(0.2 * u / d[w], fs_), 0.03f);
                wires += sing * 0.010 / (1.0 + w) * wireBand_[w].band;
            }
        }
        // a pink noise (equal energy per octave: Kellet's filter), limited to 200 Hz-7 kHz (one pole each): what
        // countless stalks and leaves brushing together make (the barley field's spectrum: flat per
        // octave from 63 Hz to 4 kHz, falling above)
        const double w = double(noise());
        pink_[0] = 0.99886 * pink_[0] + w * 0.0555179, pink_[1] = 0.99332 * pink_[1] + w * 0.0750759;
        pink_[2] = 0.96900 * pink_[2] + w * 0.1538520, pink_[3] = 0.86650 * pink_[3] + w * 0.3104856;
        pink_[4] = 0.55000 * pink_[4] + w * 0.5329522, pink_[5] = -0.7616 * pink_[5] - w * 0.0168980;
        const double pink = 0.11 * (pink_[0] + pink_[1] + pink_[2] + pink_[3] + pink_[4] + pink_[5] + pink_[6] + w * 0.5362);
        pink_[6] = w * 0.115926;
        rustleLp_[0] += (pink - rustleLp_[0]) * rustleLpK, rustleLp_[1] = rustleLp_[0];
        rustleHp_ += (rustleLp_[1] - rustleHp_) * rustleHpK;
        const double rustle = rustleLp_[1] - rustleHp_;
        // the trees: each swell goes through them (a fraction of a second behind); the leaves are
        // separate grains of that rustle, tens of ms each
        leafSwell_ += (s * std::max(0.0, 1.0 + 0.8 * gust_) - leafSwell_) * dt / 0.35;
        if (double(noise()) * 0.5 + 0.5 < hb.forest * hush * 220.0 * leafSwell_ * dt) leafEnv_ += 0.2 + 0.8 * uniform();
        leafEnv_ *= leafDecay;
        leafBand_.step(float(leafEnv_ * rustle), leafF, 0.7f);
        // grass and crops: a dense, steady rustle swelling with the wind
        grassSwell_ += (s * std::max(0.0, 1.0 + 0.5 * gust_) - grassSwell_) * dt / 0.6;
        sig += kLeaves * leafBand_.band + hb.grass * hush * kGrass * grassSwell_ * rustle;

        // rain: a hiss, a low roar on the ground, the drops near by
        if (in_.rain > 0.001) {
            rainBand_.step(noise(), rainF, 1.4f);
            rainLow_.step(noise(), rainLowF, 1.0f);
            if (double(noise()) * 0.5 + 0.5 < in_.rain * 2500.0 * dt) dropEnv_ += std::pow(uniform(), 3.0);
            dropEnv_ *= dropDecay;
            dropBand_.step(float(dropEnv_) * noise(), dropF, 0.9f);
            sig += in_.rain * (0.045 * rainBand_.band + 0.03 * rainLow_.band) + std::sqrt(in_.rain) * 0.12 * dropBand_.band;
        }
        // water: a slow wash; a town: a distant hum
        if (hb.water > 0.001) {
            waterMod_ += 0.11 * dt;
            waterMod_ -= std::floor(waterMod_);
            waterBand_.step(noise(), waterF, 1.0f);
            sig += hb.water * 0.04 * (0.55 + 0.45 * std::sin(2.0 * kPi * waterMod_)) * waterBand_.band;
        }
        if (hb.town > 0.001) {
            townLow_.step(noise(), townF, 1.2f);
            sig += hb.town * 0.05 * townLow_.band;
        }

        // birds: by the hour, fewer in rain, hard wind and cold
        const double quiet = (1.0 - 0.85 * std::clamp(in_.rain, 0.0, 1.0)) * (1.0 - smoothstep(8.0, 16.0, in_.wind)) * hush;
        const double activity = birdHour(in_.hour) * quiet * hb.birds * std::clamp(hb.forest + 0.35 * hb.grass + 0.15 * hb.town, 0.0, 1.2);
        float song = 0.0f;
        for (Bird& b : birds_) song += stepBird(b, activity, dt);
        sig += 0.15 * song;
        // crickets at night in grass: chirps of three pulses
        const double insects = insectHour(in_.hour) * (1.0 - std::clamp(in_.rain, 0.0, 1.0)) * (1.0 - std::clamp(3.0 * in_.snow, 0.0, 1.0)) *
                               (1.0 - smoothstep(5.0, 10.0, in_.wind)) * std::clamp(hb.grass + 0.5 * hb.forest, 0.0, 1.0);
        cricketLevel_ += (insects - cricketLevel_) * k;
        if (cricketLevel_ > 0.001) {
            cricketPulse_ += cricketRate_ * dt;
            cricketPulse_ -= std::floor(cricketPulse_);
            cricketPhase_ += cricketHz_ * dt;
            cricketPhase_ -= std::floor(cricketPhase_);
            const double p = cricketPulse_ * 1.0 / cricketRate_ / 0.022; // pulses of 22 ms from the chirp's start
            const double env = p < 5.0 && std::fmod(p, 2.0) < 1.0 ? std::pow(std::sin(kPi * std::fmod(p, 1.0)), 2.0) : 0.0;
            sig += cricketLevel_ * 0.035 * env * std::sin(2.0 * kPi * cricketPhase_);
        }

        sig += wires;
        if (recorded_) sig = wires; // (the recordings have the rest)
        double v = sig * open * in_.level;
        v = std::tanh(v * 1.5) / 1.5;
        o = std::int16_t(std::lround(std::clamp(v, -1.0, 1.0) * 32000.0));
    }
}

// ---- the recorded beds

const char* bedName(Bed b) {
    static constexpr const char* names[kBeds]{"wind_trees", "wind_grass", "wind_strong", "rain_soft", "rain_heavy", "birds_dawn",
                                              "birds_day",  "crickets",   "cicadas",     "stream",    "town"};
    return names[int(b)];
}

namespace {
// How much of the year a creature sings in (1 its season, 0 not); month 0: not known (a summer's day).
double season(int month, std::initializer_list<double> perMonth) {
    if (month < 1 || month > 12) return std::data(perMonth)[6];
    return std::data(perMonth)[month - 1];
}
// The beds' loudness against each other (every recording is normalised to −24 LUFS)
constexpr std::array<double, kBeds> kBedMix{1.0, 0.9, 1.2, 0.8, 1.3, 0.55, 0.5, 0.45, 0.6, 0.6, 0.5};
constexpr double kBedLevel = 0.55; // all of them against the synthesis (and the trains)
constexpr double kCrossfade = 4.0; // s
constexpr double kMinStay = 25.0, kMaxStay = 70.0; // s in one recording before the next
} // namespace

std::array<double, kBeds> bedLevels(const AmbienceInput& in) {
    std::array<double, kBeds> l{};
    const Habitat& h = in.habitat;
    const double u = in.wind, rain = std::clamp(in.rain, 0.0, 1.0), snow = std::clamp(in.snow, 0.0, 1.0);
    const double hush = 1.0 - 0.6 * snow;
    // wind: the leaves and the grass in a breeze (louder the harder it blows), a gale's roar
    const double breeze = smoothstep(0.3, 3.0, u) * std::clamp(u / 6.0, 0.35, 1.4) * (1.0 - 0.5 * smoothstep(9.0, 15.0, u));
    l[int(Bed::WindTrees)] = h.forest * breeze * hush;
    l[int(Bed::WindGrass)] = h.grass * breeze * hush;
    l[int(Bed::WindStrong)] = smoothstep(7.0, 14.0, u) * (0.7 + 0.3 * smoothstep(14.0, 22.0, u));
    // rain: light, then heavy
    l[int(Bed::RainSoft)] = std::min(1.0, rain * 3.0) * (1.0 - 0.8 * smoothstep(0.5, 0.9, rain));
    l[int(Bed::RainHeavy)] = smoothstep(0.45, 0.9, rain);
    // birds: the dawn chorus, the day's; fewer in rain, wind, cold, winter
    const double quiet = (1.0 - 0.85 * rain) * (1.0 - smoothstep(8.0, 16.0, u)) * hush;
    const double where = h.birds * std::clamp(h.forest + 0.35 * h.grass + 0.15 * h.town, 0.0, 1.2);
    const double year = season(in.month, {0.3, 0.35, 0.7, 1.0, 1.0, 1.0, 0.9, 0.8, 0.7, 0.55, 0.4, 0.3});
    const double hr = in.hour;
    l[int(Bed::BirdsDawn)] = std::exp(-0.5 * std::pow((hr - 5.6) / 0.9, 2.0)) * quiet * where * year;
    l[int(Bed::BirdsDay)] = std::max(smoothstep(6.0, 8.0, hr) * (1.0 - smoothstep(17.5, 19.5, hr)) * 0.8, 0.5 * std::exp(-0.5 * std::pow((hr - 18.8) / 0.6, 2.0))) * quiet * where * year;
    // insects: crickets at night from late summer, cicadas on high-summer days
    const double dry = (1.0 - rain) * (1.0 - std::clamp(3.0 * snow, 0.0, 1.0)) * (1.0 - smoothstep(6.0, 11.0, u));
    l[int(Bed::Crickets)] = insectHour(hr) * dry * std::clamp(h.grass + 0.5 * h.forest, 0.0, 1.0) *
                            season(in.month, {0, 0, 0, 0.1, 0.3, 0.6, 0.8, 1.0, 1.0, 0.8, 0.3, 0});
    l[int(Bed::Cicadas)] = smoothstep(8.0, 10.0, hr) * (1.0 - smoothstep(18.0, 19.5, hr)) * dry * std::clamp(h.forest + 0.3 * h.town + 0.2 * h.grass, 0.0, 1.0) *
                           season(in.month, {0, 0, 0, 0, 0, 0.2, 0.9, 1.0, 0.4, 0, 0, 0});
    l[int(Bed::Stream)] = h.water;
    l[int(Bed::Town)] = h.town;
    for (int b = 0; b < kBeds; ++b) l[std::size_t(b)] *= kBedMix[std::size_t(b)];
    return l;
}

struct AmbienceClips::State {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::pair<int, std::size_t>> queue;
    std::map<std::pair<int, std::size_t>, Clip> cache;
    std::set<std::pair<int, std::size_t>> pending;
    bool quit = false;
    std::thread thread;
};

namespace {
AmbienceClips::Clip loadClip(const std::filesystem::path& file) {
    phx::PCMMono16 pcm;
    std::string error;
    if (!phx::loadWav(file, pcm, error) || pcm.samples.empty()) {
        phx::log::warn("ambience: {}: {}", file.filename().string(), error.empty() ? "empty" : error);
        return std::make_shared<const std::vector<std::int16_t>>();
    }
    if (pcm.sampleRate == kRate) return std::make_shared<const std::vector<std::int16_t>>(std::move(pcm.samples));
    // (another rate: linearly resampled to the stream's)
    const double step = double(pcm.sampleRate) / kRate;
    std::vector<std::int16_t> out(std::size_t(double(pcm.samples.size()) / step));
    for (std::size_t i = 0; i < out.size(); ++i) {
        const double x = double(i) * step;
        const std::size_t k = std::min(std::size_t(x), pcm.samples.size() - 2);
        const double f = x - double(k);
        out[i] = std::int16_t(std::lround(pcm.samples[k] * (1.0 - f) + pcm.samples[k + 1] * f));
    }
    return std::make_shared<const std::vector<std::int16_t>>(std::move(out));
}
constexpr std::size_t kCacheIdle = 6; // recordings kept loaded that nobody plays
} // namespace

AmbienceClips::AmbienceClips(std::array<std::vector<std::filesystem::path>, kBeds> files, bool blocking)
    : files_(std::move(files)), blocking_(blocking), state_(std::make_unique<State>()) {
    if (blocking_ || empty()) return;
    state_->thread = std::thread([s = state_.get(), this] {
        for (;;) {
            std::pair<int, std::size_t> key;
            {
                std::unique_lock l(s->mutex);
                s->wake.wait(l, [&] { return s->quit || !s->queue.empty(); });
                if (s->quit) return;
                key = s->queue.front();
                s->queue.pop_front();
            }
            Clip c = loadClip(files_[std::size_t(key.first)][key.second]);
            std::lock_guard l(s->mutex);
            s->cache[key] = std::move(c);
            s->pending.erase(key);
            // drop what no voice holds, beyond a few
            std::size_t idle = 0;
            for (auto it = s->cache.begin(); it != s->cache.end();) {
                if (it->second.use_count() == 1 && ++idle > kCacheIdle) it = s->cache.erase(it);
                else ++it;
            }
        }
    });
}

AmbienceClips::~AmbienceClips() {
    {
        std::lock_guard l(state_->mutex);
        state_->quit = true;
    }
    state_->wake.notify_all();
    if (state_->thread.joinable()) state_->thread.join();
}

std::array<std::vector<std::filesystem::path>, kBeds> AmbienceClips::installed() {
    std::array<std::vector<std::filesystem::path>, kBeds> out;
    for (int b = 0; b < kBeds; ++b) out[std::size_t(b)] = assets::ambienceClips(bedName(Bed(b)));
    return out;
}

bool AmbienceClips::empty() const {
    return std::ranges::all_of(files_, [](const auto& v) { return v.empty(); });
}

AmbienceClips::Clip AmbienceClips::get(Bed b, std::size_t index) {
    const auto& list = files_[std::size_t(b)];
    if (index >= list.size()) return nullptr;
    const std::pair<int, std::size_t> key{int(b), index};
    std::lock_guard l(state_->mutex);
    if (auto it = state_->cache.find(key); it != state_->cache.end()) return it->second;
    if (blocking_) {
        Clip c = loadClip(list[index]);
        state_->cache[key] = c;
        std::size_t idle = 0;
        for (auto it = state_->cache.begin(); it != state_->cache.end();) {
            if (it->second.use_count() == 1 && it->first != key && ++idle > kCacheIdle) it = state_->cache.erase(it);
            else ++it;
        }
        return c;
    }
    if (state_->pending.insert(key).second) state_->queue.push_back(key), state_->wake.notify_one();
    return nullptr;
}

AmbienceBeds::AmbienceBeds(std::shared_ptr<AmbienceClips> clips, int sampleRate, std::uint32_t seed)
    : clips_(std::move(clips)), fs_(sampleRate), rng_(seed | 1u) {}

double AmbienceBeds::uniform() {
    rng_ ^= rng_ << 13, rng_ ^= rng_ >> 17, rng_ ^= rng_ << 5;
    return double(rng_) / 4294967296.0;
}

// The next recording of a bed (another one than now, when there are others), from a random place
// in it; crossfaded from the one playing. Nothing yet if it is still loading.
void AmbienceBeds::start(Layer& l, Bed b, bool crossfade) {
    const std::size_t n = clips_->count(b);
    if (n == 0) return;
    std::size_t index = std::size_t(uniform() * double(n)) % n;
    if (n > 1 && l.clip && index == l.index) index = (index + 1 + std::size_t(uniform() * double(n - 1))) % n;
    AmbienceClips::Clip c = clips_->get(b, index);
    if (!c || c->size() < std::size_t(fs_) * 10) {
        if (c) l.untilNext = 5.0; // (a broken or short one: try another soon)
        return;
    }
    const double room = double(c->size()) - (kMinStay + kCrossfade) * fs_;
    if (crossfade && l.clip) l.prev = std::move(l.clip), l.prevPos = l.pos, l.fade = 0.0;
    else l.prev.reset(), l.fade = 1.0;
    l.clip = std::move(c), l.index = index;
    l.pos = room > 0.0 ? uniform() * room : 0.0;
    const double left = double(l.clip->size()) - l.pos;
    l.untilNext = std::min(kMinStay + (kMaxStay - kMinStay) * uniform(), left / fs_ - kCrossfade - 0.5);
}

void AmbienceBeds::mix(std::span<float> out) {
    const double dt = 1.0 / fs_, seconds = double(out.size()) * dt;
    const double k = 1.0 - std::exp(-dt / 1.5); // (a bed swells or fades over a few seconds)
    for (int b = 0; b < kBeds; ++b) {
        Layer& l = layers_[std::size_t(b)];
        const double target = target_[std::size_t(b)];
        if (target < 1e-4 && l.gain < 1e-4) {
            l.gain = 0.0;
            if ((l.idle += seconds) > 10.0) l.clip.reset(), l.prev.reset(); // (silent a while: let it go)
            continue;
        }
        l.idle = 0.0;
        if (!l.clip) start(l, Bed(b), false);
        else if ((l.untilNext -= seconds) <= 0.0 && l.fade >= 1.0) start(l, Bed(b), true);
        if (!l.clip) continue;
        const std::vector<std::int16_t>& c = *l.clip;
        const std::vector<std::int16_t>* p = l.prev ? l.prev.get() : nullptr;
        const double fadeStep = dt / kCrossfade;
        for (float& o : out) {
            l.gain += (target - l.gain) * k;
            const std::size_t i = std::size_t(l.pos);
            double v = i < c.size() ? double(c[i]) : 0.0;
            if (p) {
                const std::size_t j = std::size_t(l.prevPos);
                const double a = std::sin(0.5 * kPi * l.fade), bgain = std::cos(0.5 * kPi * l.fade); // (equal power)
                v = v * a + (j < p->size() ? double((*p)[j]) : 0.0) * bgain;
                l.prevPos += 1.0;
                if ((l.fade += fadeStep) >= 1.0) l.fade = 1.0, p = nullptr;
            }
            l.pos += 1.0;
            o += float(v / 32768.0 * l.gain);
        }
        if (!p) l.prev.reset();
        if (l.pos >= double(c.size()) - kCrossfade * fs_) l.untilNext = 0.0; // (near its end: on to the next)
    }
}

AmbienceVoice::AmbienceVoice(std::shared_ptr<AmbienceClips> clips, int sampleRate, std::uint32_t seed) : synth_(sampleRate, seed) {
    if (clips && !clips->empty()) {
        beds_ = std::make_unique<AmbienceBeds>(std::move(clips), sampleRate, seed ^ 0x2545F491u);
        synth_.setRecordedBeds(true);
    }
}

void AmbienceVoice::set(const AmbienceInput& in) {
    synth_.set(in);
    if (beds_) beds_->set(bedLevels(in));
    targetLevel_ = in.level, targetOpen_ = 1.0 - std::clamp(in.enclosed, 0.0, 1.0);
}

void AmbienceVoice::render(std::span<std::int16_t> out) {
    synth_.render(out);
    if (!beds_) return;
    mix_.assign(out.size(), 0.0f);
    beds_->mix(mix_);
    const double k = 1.0 - std::exp(-1.0 / (0.6 * kRate));
    for (std::size_t i = 0; i < out.size(); ++i) {
        level_ += (targetLevel_ - level_) * k, open_ += (targetOpen_ - open_) * k;
        const double v = double(out[i]) / 32000.0 + kBedLevel * double(mix_[i]) * level_ * open_;
        out[i] = std::int16_t(std::lround(std::clamp(std::tanh(v * 1.2) / 1.2, -1.0, 1.0) * 32000.0));
    }
}

// ---- the game's voices

struct Ambience::Voice {
    Voice(std::shared_ptr<AmbienceClips> clips, std::uint32_t seed) : voice(std::move(clips), kRate, seed) {}
    std::mutex mutex;
    AmbienceVoice voice;
};

Ambience::Ambience(phx::AudioSystem& audio, AmbienceMap map, double volume)
    : audio_(audio), map_(std::move(map)), volume_(volume), clips_(std::make_shared<AmbienceClips>(AmbienceClips::installed())) {
    if (clips_->empty()) phx::log::info("ambience: synthesised (no recordings in data/assets/sounds/ambience: tools/FetchAssets.sh)");
    else {
        std::string counts;
        for (int b = 0; b < kBeds; ++b) counts += std::format("{}{} {}", b ? ", " : "", bedName(Bed(b)), clips_->count(Bed(b)));
        phx::log::info("ambience: recordings: {}", counts);
    }
    for (std::size_t i = 0; i < voices_.size(); ++i) {
        voices_[i] = std::make_shared<Voice>(clips_, 0x6A09E667u * std::uint32_t(i + 1));
        std::shared_ptr<Voice> v = voices_[i];
        streams_[i] = audio_.playStream(kRate, [v](std::span<std::int16_t> out) {
            std::lock_guard l(v->mutex);
            v->voice.render(out);
        }, phx::SoundAnchor{-1, glm::dvec3(0.0, -1e7, 0.0)}, 8.0, volume_);
    }
}

Ambience::~Ambience() {
    for (unsigned s : streams_)
        if (s) audio_.stop(s);
}

void Ambience::update(const AmbienceInput& base, double trackPos, double enclosed, const double p[3], const double r[3]) {
    AmbienceInput in = base;
    in.habitat = map_.at(trackPos);
    in.enclosed = enclosed;
    for (std::size_t i = 0; i < voices_.size(); ++i) {
        {
            std::lock_guard l(voices_[i]->mutex);
            voices_[i]->voice.set(in);
        }
        // to the listener's left and right, a few metres out (outside the cab: muffled in it)
        const double side = i == 0 ? -5.0 : 5.0;
        audio_.setAnchor(streams_[i], phx::SoundAnchor{-1, glm::dvec3(p[0] + side * r[0], p[1] + 1.0, p[2] + side * r[2])});
    }
}

} // namespace ots
