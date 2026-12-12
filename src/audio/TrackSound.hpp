#pragma once
// What a passing train leaves at the listener's side of the track (docs/architecture.md "사운드" —
// 주행음 합성): sources fixed to the ground, not riding on a car.
//
//   track  the rail is a long beam: the wheels' roughness excites it and its vibration runs along it
//          from every wheel, falling off with distance at the track decay rate — a few dB per metre
//          at low frequencies, about 1 dB/m round 1 kHz where the pads let the rail ring freely
//          (Thompson, TWINS; Pieren et al. assign the track to fixed sources where the decay rate is
//          low). The stretch of rail by the listener therefore sings before the train arrives and
//          after its last wheel has gone, and it does not move: no Doppler.
//   wake   the turbulent wake behind the tail: broadband rushing that goes on for a second or two
//          after the train has passed, growing with speed like the train's aerodynamic noise.
#include <array>
#include <cstdint>
#include <span>

namespace ots {

struct TrackSoundInput {
    double speed = 0.0;              // m/s (magnitude)
    std::array<float, 320> axles{};  // every axle's distance along the track from the listener's point (m, signed)
    int axleCount = 0;
    double axleLoad = 1.0;           // mean axle load / 14.3 t
    double tail = 0.0;               // the tail's distance (signed, + ahead of the point the train goes to)
    double level = 1.0;
};

class TrackSoundSynth {
public:
    TrackSoundSynth(int sampleRate, std::uint32_t seed);
    void set(const TrackSoundInput& in);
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
    float noise();
    int fs_;
    std::uint32_t rng_;
    TrackSoundInput in_{};
    bool tailKnown_ = false;
    double lastTail_ = 0.0;
    static constexpr int kBands = 6;
    std::array<Svf, kBands> band_{};
    std::array<float, kBands> bandF_{}, target_{}, amp_{};
    Svf wakeBand_, wakeGust_;
    float wake_ = 0.0f, wakeDecay_ = 1.0f, wakeAmp_ = 0.0f;
};

} // namespace ots
