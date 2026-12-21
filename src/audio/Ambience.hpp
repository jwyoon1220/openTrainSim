#pragma once
// The sound of the place around the listener (docs/architecture.md "공간 소리"), generated:
// wind (its speed and gusts from the weather; the overhead wires singing in a strong one), rain,
// leaves rustling in a forest, grass in a field, birds by day (a dawn chorus), insects at night,
// a town's distant hum. What lies along the track (forest, field, town, water) is route content:
// "<route>.ambience.json" (docs/ambience.md); without it, a country line. Quiet in tunnels.
#include <array>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace phx {
class AudioSystem;
}

namespace ots {

struct Route;

// What lies around the track at one place (0..1 each).
struct Habitat {
    double forest = 0.3; // trees: leaves in the wind, most of the birds
    double grass = 0.6;  // fields, embankments: grass in the wind, crickets at night
    double water = 0.0;  // a river, the sea: a low wash
    double town = 0.1;   // buildings, roads: a distant hum, fewer birds
    double birds = 1.0;  // how many birds (a multiplier)
};

// A named kind of place (country, forest, field, town, water); false: unknown.
bool habitatPreset(std::string_view name, Habitat& out);

// Habitats along the track: a default and zones (track position ranges) over it.
struct AmbienceMap {
    struct Zone {
        double from = 0.0, to = 0.0;
        Habitat habitat;
    };
    Habitat base;
    std::vector<Zone> zones;
    [[nodiscard]] Habitat at(double trackPos) const; // (blended over 50 m at a zone's ends)
};

// "<route stem>.ambience.json" beside the route, or empty.
std::filesystem::path findAmbienceFile(const std::filesystem::path& routeFile);
// The route's map (its file, else the default country line); `warning` set on a bad file.
AmbienceMap loadAmbienceMap(const Route& route, std::string* warning = nullptr);

// The synthesiser's inputs.
struct AmbienceInput {
    double wind = 4.0;      // m/s near the ground
    double rain = 0.0;      // 0..1
    double snow = 0.0;      // 0..1 (lying snow hushes; the cold silences insects, most birds)
    double hour = 12.0;     // local time, 0..24
    double enclosed = 0.0;  // 0 open … 1 in a tunnel (nothing outside heard)
    int month = 0;          // 1..12 (cicadas in high summer, crickets late summer to autumn); 0: not known
    Habitat habitat;
    double level = 1.0;
};

// One mono voice of the ambience (the game plays two, apart, for width).
class AmbienceSynth {
public:
    AmbienceSynth(int sampleRate, std::uint32_t seed);
    void set(const AmbienceInput& in) { target_ = in; }
    // With the recorded beds playing: only what no recording has (the overhead wires singing).
    void setRecordedBeds(bool on) { recorded_ = on; }
    void render(std::span<std::int16_t> out);

private:
    struct Svf {
        float low = 0, band = 0;
        void step(float x, float f, float q) {
            low += f * band;
            const float high = x - low - q * band;
            band += f * high;
        }
    };
    struct Bird { // one bird's song: a phrase of syllables, each a pitch sweep
        double baseHz = 3000, sweep = 1.0, syllable = 0.08, gap = 0.05, vibrato = 0.0;
        int syllables = 4;
        double wait = 3.0;  // s to its next song
        int left = 0;       // syllables left in the song
        double t = 0.0;     // time in the current syllable (or gap)
        bool inGap = false;
        double phase = 0.0, level = 0.5, songLevel = 1.0;
    };
    float noise();
    double uniform() { return 0.5 + 0.5 * double(noise()); }
    void newSong(Bird& b, double activity);
    float stepBird(Bird& b, double activity, double dt);

    int fs_;
    std::uint32_t rng_;
    bool recorded_ = false;
    AmbienceInput target_, in_;
    // wind
    double gust_ = 0.0, gustSlow_ = 0.0; // Ornstein-Uhlenbeck processes (s ~2 s, ~12 s)
    Svf windLow_, windMid_, wireBand_[3];
    double wirePhase_[3]{};
    // leaves and grass: grains
    double leafEnv_ = 0.0, leafSwell_ = 0.0, grassSwell_ = 0.0;
    std::array<double, 7> pink_{};
    std::array<double, 2> rustleLp_{};
    double rustleHp_ = 0.0;
    Svf leafBand_;
    // rain: drops
    double dropEnv_ = 0.0;
    Svf rainBand_, rainLow_, dropBand_;
    // water, town
    Svf waterBand_, townLow_;
    double waterMod_ = 0.0;
    // birds, insects
    std::array<Bird, 5> birds_;
    double cricketPhase_ = 0.0, cricketHz_ = 4300.0, cricketPulse_ = 0.0, cricketRate_ = 2.5, cricketLevel_ = 0.0;
};

// ---- the recorded beds (data/assets/sounds/ambience/<category>/, tools/FetchAssets.sh)

enum class Bed : int { WindTrees, WindGrass, WindStrong, RainSoft, RainHeavy, BirdsDawn, BirdsDay, Crickets, Cicadas, Stream, Town, Count };
inline constexpr int kBeds = int(Bed::Count);
const char* bedName(Bed b); // the category's folder: "wind_trees", …
// How loud each bed is for a place, a weather and an hour (0 = silent).
std::array<double, kBeds> bedLevels(const AmbienceInput& in);

// The recordings of every bed, loaded on a thread of their own when asked for and dropped when no
// voice plays them (a recording is 90 s, 5.8 MB).
class AmbienceClips {
public:
    using Clip = std::shared_ptr<const std::vector<std::int16_t>>;
    // `blocking`: get() loads at once (offline rendering); else on the loader thread.
    explicit AmbienceClips(std::array<std::vector<std::filesystem::path>, kBeds> files, bool blocking = false);
    ~AmbienceClips();
    AmbienceClips(const AmbienceClips&) = delete;
    AmbienceClips& operator=(const AmbienceClips&) = delete;
    // data/assets' recordings (assets::ambienceClips)
    static std::array<std::vector<std::filesystem::path>, kBeds> installed();
    [[nodiscard]] bool empty() const;
    [[nodiscard]] std::size_t count(Bed b) const { return files_[std::size_t(b)].size(); }
    // The recording if it is loaded, else null (it is then asked for). Any thread.
    Clip get(Bed b, std::size_t index);

private:
    struct State;
    std::array<std::vector<std::filesystem::path>, kBeds> files_;
    bool blocking_;
    std::unique_ptr<State> state_;
};

// One voice's beds: each a recording after another (random ones, from random places in them),
// crossfaded, its loudness following bedLevels.
class AmbienceBeds {
public:
    AmbienceBeds(std::shared_ptr<AmbienceClips> clips, int sampleRate, std::uint32_t seed);
    void set(const std::array<double, kBeds>& levels) { target_ = levels; }
    void mix(std::span<float> out); // adds to `out`

private:
    struct Layer {
        AmbienceClips::Clip clip, prev;
        double pos = 0.0, prevPos = 0.0, fade = 1.0;
        std::size_t index = 0;
        double untilNext = 0.0, gain = 0.0, idle = 0.0;
    };
    double uniform();
    void start(Layer& l, Bed b, bool crossfade);
    std::shared_ptr<AmbienceClips> clips_;
    int fs_;
    std::uint32_t rng_;
    std::array<double, kBeds> target_{};
    std::array<Layer, kBeds> layers_{};
};

// One mono voice: the synthesiser and, when there are recordings, the beds.
class AmbienceVoice {
public:
    AmbienceVoice(std::shared_ptr<AmbienceClips> clips, int sampleRate, std::uint32_t seed);
    void set(const AmbienceInput& in);
    void render(std::span<std::int16_t> out);

private:
    AmbienceSynth synth_;
    std::unique_ptr<AmbienceBeds> beds_;
    std::vector<float> mix_;
    double level_ = 1.0, open_ = 1.0, bedGain_ = 0.0;
    double targetLevel_ = 1.0, targetOpen_ = 1.0;
};

// The game's ambience: two voices around the listener, fed each frame.
class Ambience {
public:
    Ambience(phx::AudioSystem& audio, AmbienceMap map, double volume);
    ~Ambience();
    Ambience(const Ambience&) = delete;
    Ambience& operator=(const Ambience&) = delete;
    // `trackPos`: where along the route (the habitat), `enclosed`: 1 in a tunnel.
    void update(const AmbienceInput& weatherAndTime, double trackPos, double enclosed, const double listener[3], const double right[3]);

private:
    struct Voice;
    phx::AudioSystem& audio_;
    AmbienceMap map_;
    double volume_;
    std::shared_ptr<AmbienceClips> clips_;
    std::array<std::shared_ptr<Voice>, 2> voices_;
    std::array<unsigned, 2> streams_{};
    double enclosed_ = 0.0;
};

} // namespace ots
