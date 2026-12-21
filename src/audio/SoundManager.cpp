#include "audio/SoundManager.hpp"
#include "audio/Ambience.hpp"
#include "phx/kernel/ThreadManager.hpp"
#include "phx/profile/Profiler.hpp"

#include "audio/Acoustics.hpp"
#include "audio/TrafficSounds.hpp"
#include "audio/TrainSounds.hpp"
#include "phx/audio/AudioSystem.hpp"
#include "phx/core/Log.hpp"
#include "sim/World.hpp"
#include "util/Paths.hpp"

#include <algorithm>
#include <format>

namespace ots {

SoundManager::SoundManager() = default;
SoundManager::~SoundManager() = default; // TrainSounds before AudioSystem (member order)

bool SoundManager::start(const SoundSettings& s, const Simulation& sim, const ObjectLibrary* lib) {
    ambience_.reset();
    places_.reset();
    playerRail_.reset();
    traffic_.reset();
    train_.reset();
    acoustics_.reset();
    audio_.reset();
    if (!s.enabled) return false;
    auto audio = std::make_unique<phx::AudioSystem>();
    audio->applicationName = "openTrainSim";
    audio->onThreadStart = [] { phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::Audio, "audio"); };
    audio->doppler = float(std::clamp(s.doppler, 0.0, 4.0));
    audio->cabMuffle = float(std::clamp(s.cabMuffle, 0.0, 1.0)); // (read when the effects are made)
    if (!audio->init(std::clamp(s.voices, 8, 256))) return false;
    if (lib && s.reverb && audio->hasEffects()) acoustics_ = std::make_unique<AcousticMap>(sim.route, *lib);
    audio->masterVolume = float(std::clamp(s.volume, 0.0, 4.0));
    audio_ = std::move(audio);
    train_ = std::make_unique<TrainSounds>(*audio_, sim);
    traffic_ = std::make_unique<TrafficSounds>(*audio_);
    // the running sound generated (joints, rolling, air, gears, squeal): instead of the run samples
    train_->setRunSamples(!s.rail.enabled);
    traffic_->setRailNoise(s.rail);
    if (s.rail.enabled) playerRail_ = std::make_unique<RailNoiseCars>(*audio_, s.rail);
    if (s.ambience) {
        std::string warning;
        AmbienceMap map = loadAmbienceMap(sim.route, &warning);
        if (!warning.empty()) phx::log::warn("sound: ambience: {}", warning);
        if (lib) places_ = std::make_unique<AcousticMap>(sim.route, *lib);
        ambience_ = std::make_unique<Ambience>(*audio_, std::move(map), std::clamp(s.ambienceVolume, 0.0, 4.0));
    }
    const TrainDef& def = sim.train->def();
    driverCar_ = std::clamp(def.spec.driverCar, 0, std::max(0, int(def.cars.size()) - 1));
    std::filesystem::path vvvf = s.vvvf;
    if (vvvf.empty()) vvvf = resolvePath(def.folder, "vvvf.json");
    if (!vvvf.empty() && vvvf != "none") {
        if (auto preset = VVVFPreset::load(vvvf)) train_->setVvvf(std::move(*preset));
        else phx::log::warn("sound: VVVF preset {}: {}", pathString(vvvf), preset.error());
    }
    return true;
}

bool SoundManager::available() const { return audio_ && audio_->available(); }

void SoundManager::hornMusic() {
    if (train_) train_->hornMusic();
}

bool SoundManager::toggleMute() {
    if (!audio_) return false;
    audio_->muted = !audio_->muted;
    return audio_->muted;
}

void SoundManager::playOnCar(const std::filesystem::path& file, int car, const glm::dvec3& position, double pitch, double volume,
                             double radius) {
    if (!available()) return;
    audio_->play(audio_->load(file), phx::SoundAnchor{car, position}, radius, pitch, volume, false);
}

void SoundManager::playAt(const std::filesystem::path& file, const glm::dvec3& position, double volume, double radius) {
    if (!available() || file.empty()) return;
    audio_->play(audio_->load(file), phx::SoundAnchor{-1, position}, radius, 1.0, volume, false);
}

void SoundManager::playRadio(std::vector<short> pcm, int rate) {
    const auto lock = audio_ ? audio_->lock() : std::unique_lock<std::recursive_mutex>(); // (the audio thread runs the streams: radio queue, VVVF, alarm)
    if (!available() || pcm.empty()) return;
    radioQueue_.push_back(std::move(pcm));
    if (radioStream_) return;
    // the cab radio: near the driver's position, a small radius (heard in the cab)
    radioStream_ = audio_->playStream(
        rate,
        [this](std::span<int16_t> out) {
            std::size_t i = 0;
            while (i < out.size() && !radioQueue_.empty()) {
                const std::vector<short>& cur = radioQueue_.front();
                const std::size_t n = std::min(out.size() - i, cur.size() - radioPos_);
                std::copy_n(cur.begin() + std::ptrdiff_t(radioPos_), n, out.begin() + std::ptrdiff_t(i));
                i += n, radioPos_ += n;
                if (radioPos_ == cur.size()) radioQueue_.erase(radioQueue_.begin()), radioPos_ = 0;
            }
            std::fill(out.begin() + std::ptrdiff_t(i), out.end(), int16_t(0));
        },
        phx::SoundAnchor{driverCar_, glm::dvec3(0.4, 1.8, 0.0)}, 3.0, 1.0);
}

void SoundManager::startLiveRadio(std::function<void(std::span<short>)> fill, int rate) {
    if (!available()) return;
    audio_->playStream(rate, [f = std::move(fill)](std::span<int16_t> out) { f({reinterpret_cast<short*>(out.data()), out.size()}); },
                       phx::SoundAnchor{driverCar_, glm::dvec3(0.4, 1.8, 0.0)}, 3.0, 1.0);
}

void SoundManager::update(Simulation& sim, double dt, const SoundListener& l) {
    const auto lock = audio_ ? audio_->lock() : std::unique_lock<std::recursive_mutex>(); // (the audio thread runs the streams: radio queue, VVVF, alarm)
    PHX_PROFILE_SCOPE("SoundManager::update");
    if (!available() || !train_) return;
    // the player's train (a spectator has none: its sounds far out of hearing)
    const bool own = sim.playerOnTrack();
    if (own) train_->update(sim, sim.paused ? 0.0 : dt * sim.timeFactor);
    const auto& cars = sim.train->cars;
    frames_.resize(cars.size());
    for (std::size_t i = 0; i < cars.size(); ++i)
        frames_[i] = own ? phx::AudioFrame{cars[i].position, cars[i].X, cars[i].Y, cars[i].Z} : phx::AudioFrame{glm::dvec3(1e7)};
    if (playerRail_) { // (its cars are frames 0…; inside the cab, the driver's car is around the listener)
        const TrainSim& t = *sim.train;
        double maxAccel = 0.1; // (the strongest notch at standstill)
        for (const AccelerationCurve& c : t.def().spec.power) maxAccel = std::max(maxAccel, c.at(0.0));
        const double torque = std::clamp(t.motorAcceleration / maxAccel, 0.0, 1.0);
        const double brake = std::clamp(t.brakeCylinder / std::max(1.0, t.def().spec.bcServiceMax), 0.0, 1.0);
        if (own) playerRail_->update(t, 0, int(cars.size()), l.position, l.interior ? driverCar_ : -1, torque, brake);
        else playerRail_->stop();
    }
    if (traffic_) traffic_->update(sim, dt, l.position, frames_); // (their frames after the player's cars)
    if (ambience_) { // the place around: the weather, the hour, what lies there, a tunnel
        const double at = sim.train->front - 0.5 * sim.train->length();
        const phx::AcousticSpace space = places_ ? places_->at(at) : phx::AcousticSpace::Open;
        const double enclosed = space == phx::AcousticSpace::Tunnel ? 1.0 : space == phx::AcousticSpace::Station ? 0.2 : 0.0;
        AmbienceInput in;
        in.wind = 0.5 * wind_; // (the weather's is at the clouds' height: near the ground about half)
        in.rain = rain_, in.snow = snow_, in.month = month_;
        in.hour = std::fmod(std::fmod(sim.time / 3600.0, 24.0) + 24.0, 24.0);
        const double p[3]{l.position.x, l.position.y, l.position.z}, r[3]{l.right.x, l.right.y, l.right.z};
        ambience_->update(in, at, enclosed, p, r);
    }
    if (acoustics_) audio_->setEnvironment(acoustics_->at(sim.train->front - 0.5 * sim.train->length()));
    audio_->update(dt, {l.position, l.right, l.up, l.forward, l.interior ? driverCar_ : -1}, frames_);
}

std::string SoundManager::status() const {
    if (!available()) return {};
    std::string s = std::format("sound {} playing, {} audible{}", audio_->activeSounds(), audio_->audibleVoices(), audio_->muted ? " (muted)" : "");
    if (const VVVFSynth* v = train_ ? train_->vvvf() : nullptr) s += std::format(" | VVVF {:.1f} Hz {}", v->fundamentalHz(), v->stageName());
    return s;
}

} // namespace ots
