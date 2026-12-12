#include "audio/TrackSound.hpp"

#include <algorithm>
#include <cmath>

namespace ots {

namespace {
constexpr double kPi = 3.14159265358979323846;
// octave bands and the track decay rate in each (dB/m; a ballasted track with soft rail pads)
constexpr std::array<double, 6> kHz{250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0};
constexpr std::array<double, 6> kDecay{4.0, 1.5, 0.8, 1.0, 1.6, 2.5};
// the rail's radiation in each band at 100 km/h from one axle's stretch (rolling noise peaks round 1 kHz)
constexpr std::array<double, 6> kLevel{0.40, 0.60, 0.60, 0.25, 0.06, 0.012};
// fitted: the wake to how a KTX at 300 km/h falls off after its tail (1imrmOCWw4c: −6, −8, −10,
// −11, −13 dB at ¼ s steps), the track a little under the cars' own rail radiation while they pass
constexpr double kTrackGain = 0.025, kWakeGain = 2.0, kWakeTau = 2.0;
constexpr double kRefSpeed = 27.7777778;
} // namespace

TrackSoundSynth::TrackSoundSynth(int sampleRate, std::uint32_t seed) : fs_(sampleRate), rng_(seed | 1u) {
    for (int b = 0; b < kBands; ++b) bandF_[std::size_t(b)] = float(2.0 * std::sin(kPi * std::min(kHz[std::size_t(b)], 0.2 * fs_) / fs_));
    wakeDecay_ = float(std::exp(-1.0 / (kWakeTau * fs_)));
}

float TrackSoundSynth::noise() {
    rng_ ^= rng_ << 13, rng_ ^= rng_ >> 17, rng_ ^= rng_ << 5;
    return float(int32_t(rng_)) * (1.0f / 2147483648.0f);
}

void TrackSoundSynth::set(const TrackSoundInput& in) {
    in_ = in;
    // the rail at the listener's point: every axle's vibration, decayed along the rail to here
    const double v = std::abs(in.speed), rolling = std::pow(v / kRefSpeed, 1.5) * std::sqrt(in.axleLoad);
    for (int b = 0; b < kBands; ++b) {
        const double k = kDecay[std::size_t(b)] * std::log(10.0) / 10.0; // (energy per metre)
        double e = 0.0;
        for (int i = 0; i < in.axleCount; ++i) e += std::exp(-k * std::abs(double(in.axles[std::size_t(i)])));
        target_[std::size_t(b)] = float(kTrackGain * kLevel[std::size_t(b)] * rolling * std::sqrt(e) * in.level);
    }
    // the tail going past the point starts the wake
    if (tailKnown_ && in.axleCount > 0 && (lastTail_ > 0.0) != (in.tail > 0.0))
        wakeAmp_ = float(kWakeGain * std::pow(v / 83.0, 3.0) * in.level), wake_ = 1.0f;
    lastTail_ = in.tail, tailKnown_ = true;
}

void TrackSoundSynth::render(std::span<std::int16_t> out) {
    const float smooth = 1.0f - std::exp(-1.0f / (0.02f * float(fs_)));
    const float wakeF = float(2.0 * std::sin(kPi * 450.0 / fs_)), gustF = float(2.0 * std::sin(kPi * 5.0 / fs_));
    for (std::int16_t& o : out) {
        float s = 0.0f;
        for (int b = 0; b < kBands; ++b) {
            amp_[std::size_t(b)] += (target_[std::size_t(b)] - amp_[std::size_t(b)]) * smooth;
            band_[std::size_t(b)].step(noise(), bandF_[std::size_t(b)], 1.4f); // (an octave wide)
            s += amp_[std::size_t(b)] * band_[std::size_t(b)].band;
        }
        // the wake: rushing round a few hundred Hz, gusting, dying away
        wake_ *= wakeDecay_;
        wakeBand_.step(noise(), wakeF, 1.6f);
        wakeGust_.step(noise(), gustF, 0.7f);
        s += wakeAmp_ * wake_ * (0.6f + 4.0f * std::abs(wakeGust_.low)) * wakeBand_.band;
        o = std::int16_t(std::clamp(s, -1.0f, 1.0f) * 32767.0f);
    }
}

} // namespace ots
