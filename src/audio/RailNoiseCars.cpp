// The cars of a train with their generated running sound, synthesised on a thread of its own.
#include "audio/RailNoiseCars.hpp"

#include "audio/TrackSound.hpp"
#include "phx/core/ThreadRole.hpp"
#include "phx/kernel/ThreadManager.hpp"
#include "sim/Train.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace ots {

namespace {
constexpr int kRate = 32000;              // (enough for what rails make; a stream per car)
constexpr double kRadius = 8.0;           // the audio system's distance law: full within ~2 radii
constexpr int kNearestCars = 8;           // cars of a train synthesised: the nearest (a long train's far end is 20 dB down)
constexpr double kRange = 600.0;          // m: none farther (by then ~37 dB down: the tail fades out, not cut off)
constexpr std::size_t kRing = 8192;       // samples (256 ms)
constexpr std::size_t kAhead = 1600;      // rendered ahead of the stream (50 ms)
constexpr std::size_t kBlock = 256;
} // namespace

// One car's synthesis: the synthesiser (the rail thread's alone), its next inputs, its ring.
struct RailVoice {
    RailVoice(int rate, std::uint32_t seed) : synth(rate, seed), track(rate, seed ^ 0x5bd1e995u) {}
    RailNoiseSynth synth;
    TrackSoundSynth track;   // (the track voice: the ground's sources at the listener's side)
    bool isTrack = false;
    std::mutex inputMutex;
    RailNoiseInput input;
    TrackSoundInput trackInput;
    bool fresh = false;
    std::array<std::int16_t, kRing> ring{};
    std::atomic<std::size_t> written{0}, read{0}; // (single producer: the rail thread; single consumer: the audio thread)
    std::atomic<bool> alive{true};
    std::atomic<long> underruns{0};

    void post(const RailNoiseInput& in) {
        std::lock_guard l(inputMutex);
        input = in, fresh = true;
    }
    void post(const TrackSoundInput& in) {
        std::lock_guard l(inputMutex);
        trackInput = in, fresh = true;
    }
    // the audio thread: what is ready, silence for what is not
    void take(std::span<std::int16_t> out) {
        const std::size_t r = read.load(std::memory_order_relaxed), w = written.load(std::memory_order_acquire);
        const std::size_t n = std::min(out.size(), w - r);
        for (std::size_t i = 0; i < n; ++i) out[i] = ring[(r + i) % kRing];
        std::fill(out.begin() + std::ptrdiff_t(n), out.end(), std::int16_t(0));
        if (n < out.size()) underruns.fetch_add(1, std::memory_order_relaxed);
        read.store(r + n, std::memory_order_release);
    }
};

namespace {
// The rail thread: keeps every live voice's ring ~kAhead samples ahead of its stream.
class RailThread {
public:
    static RailThread& get() {
        static RailThread t;
        return t;
    }
    void add(std::shared_ptr<RailVoice> v) {
        std::lock_guard l(mutex_);
        voices_.push_back(std::move(v));
        wake_.notify_one();
    }

private:
    RailThread() : thread_([this] { run(); }) {}
    ~RailThread() {
        {
            std::lock_guard l(mutex_);
            quit_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }
    void run() {
        phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::Audio, "audio.rail");
        std::vector<std::shared_ptr<RailVoice>> work;
        std::array<std::int16_t, kBlock> block{};
        for (;;) {
            {
                std::unique_lock l(mutex_);
                if (quit_) return;
                std::erase_if(voices_, [](const auto& v) { return !v->alive.load(); });
                work = voices_;
            }
            bool did = false;
            for (const auto& v : work) {
                const std::size_t w = v->written.load(std::memory_order_relaxed);
                if (w - v->read.load(std::memory_order_acquire) >= kAhead) continue;
                {
                    std::lock_guard l(v->inputMutex);
                    if (v->fresh) {
                        if (v->isTrack) v->track.set(v->trackInput);
                        else v->synth.set(v->input);
                        v->fresh = false;
                    }
                }
                if (v->isTrack) v->track.render(block);
                else v->synth.render(block);
                for (std::size_t i = 0; i < kBlock; ++i) v->ring[(w + i) % kRing] = block[i];
                v->written.store(w + kBlock, std::memory_order_release);
                did = true;
            }
            if (!did) { // all ahead: wait a little (a block lasts 8 ms)
                std::unique_lock l(mutex_);
                wake_.wait_for(l, std::chrono::milliseconds(2), [&] { return quit_; });
            }
        }
    }
    std::mutex mutex_;
    std::condition_variable wake_;
    std::vector<std::shared_ptr<RailVoice>> voices_;
    bool quit_ = false;
    std::thread thread_;
};
} // namespace

void RailNoiseCars::drop(Car& c) {
    if (c.stream) audio_.stop(c.stream), c.stream = 0;
    if (c.voice) c.voice->alive = false, c.voice.reset();
}

void RailNoiseCars::update(const TrainSim& t, int frameBase, int cars, const glm::dvec3& listener, int interiorCar, double torque, double brake) {
    if (!settings_.enabled) return stop();
    cars = std::min(cars, int(t.cars.size()));
    updateTrack(t, cars, listener, interiorCar);
    for (std::size_t c = std::size_t(std::max(cars, 0)); c < cars_.size(); ++c) drop(cars_[c]);
    cars_.resize(std::size_t(std::max(cars, 0)));
    // the nearest cars within range are synthesised, the others not
    std::vector<std::pair<double, int>> near;
    for (int c = 0; c < cars; ++c)
        if (const double d = glm::length(t.cars[std::size_t(c)].position - listener); d < kRange) near.emplace_back(d, c);
    std::ranges::sort(near);
    if (near.size() > std::size_t(kNearestCars)) near.resize(std::size_t(kNearestCars));
    for (int c = 0; c < cars; ++c)
        if (cars_[std::size_t(c)].voice && std::ranges::none_of(near, [&](const auto& n) { return n.second == c; })) drop(cars_[std::size_t(c)]);
    const TrainDef& def = t.def();
    for (const auto& [distance, c] : near) {
        Car& car = cars_[std::size_t(c)];
        const CarPose& pose = t.cars[std::size_t(c)];
        RailNoiseInput in;
        in.speed = t.speed;
        // its running gear (the train folder's opentrainsim.json, else the defaults)
        if (std::size_t(c) < def.railVehicles.size()) in.vehicle = def.railVehicles[std::size_t(c)];
        // its axles: its bogies (count, distance, articulated) and their axles (railAxles)
        const CarDef* cd = std::size_t(c) < def.cars.size() ? &def.cars[std::size_t(c)] : nullptr;
        const double centre = cd ? pose.frontAxle - cd->frontAxle : 0.5 * (pose.frontAxle + pose.rearAxle);
        const bool firstOfItsKind = c == 0 || std::size_t(c - 1) >= def.railVehicles.size() || !def.railVehicles[std::size_t(c - 1)].articulated; // (an articulated set's first car has its front bogie too)
        in.axleCount = railAxles(in.vehicle, centre, cd ? cd->length : 20.0, pose.frontAxle, pose.rearAxle, firstOfItsKind, in.axles);
        in.curveRadius = t.trackPose(0.5 * (pose.frontAxle + pose.rearAxle)).curveRadius;
        in.brake = std::clamp(brake, 0.0, 1.0);
        in.motor = std::size_t(c) < def.cars.size() && def.cars[std::size_t(c)].motor;
        in.torque = in.motor ? std::clamp(torque, 0.0, 1.0) : 0.0;
        in.aero = c == 0 || c == cars - 1 ? 2.0 : 1.0; // (the nose and the tail)
        in.distance = distance;
        in.interior = c == interiorCar ? 1.0 : 0.0;
        in.jointSpacing = settings_.jointSpacing;
        in.level = 1.0;
        if (!car.voice) {
            car.voice = std::make_shared<RailVoice>(kRate, 0x9E3779B9u * std::uint32_t(c + 1) + std::uint32_t(frameBase) * 7919u);
            car.voice->post(in);
            RailThread::get().add(car.voice);
            std::shared_ptr<RailVoice> v = car.voice;
            car.stream = audio_.playStream(kRate, [v](std::span<std::int16_t> out) { v->take(out); }, phx::SoundAnchor{frameBase + c, glm::dvec3(0.0, 0.3, 0.0)},
                                           kRadius, settings_.volume * kRailStreamGain);
        } else {
            car.voice->post(in);
            audio_.setAnchor(car.stream, phx::SoundAnchor{frameBase + c, glm::dvec3(0.0, 0.3, 0.0)});
        }
    }
}

// The track by the listener: its point nearest the listener (projected on the nearest car's axis),
// every axle's distance from it along the track, the tail's.
void RailNoiseCars::updateTrack(const TrainSim& t, int cars, const glm::dvec3& listener, int interiorCar) {
    if (cars <= 0) return dropTrack();
    int nearest = 0;
    double best = 1e300;
    for (int c = 0; c < cars; ++c)
        if (const double d = glm::length(t.cars[std::size_t(c)].position - listener); d < best) best = d, nearest = c;
    const CarPose& np = t.cars[std::size_t(nearest)];
    const double along = glm::dot(listener - np.position, np.Z);
    // too far from the train for its axles to matter (the rail ~2000 m away is silent), or inside it
    if (best > kRange + 200.0 || interiorCar >= 0) return dropTrack();
    const glm::dvec3 point = np.position + np.Z * along;
    const double x0 = 0.5 * (np.frontAxle + np.rearAxle) + along * (np.frontAxle >= np.rearAxle ? 1.0 : -1.0);
    const TrainDef& def = t.def();
    TrackSoundInput in;
    in.speed = t.speed;
    const double dir = t.speed >= 0.0 ? 1.0 : -1.0; // (+: the train moving toward larger x)
    double load = 0.0;
    std::array<double, 8> ax{};
    for (int c = 0; c < cars && in.axleCount < int(in.axles.size()) - 8; ++c) {
        const CarPose& p = t.cars[std::size_t(c)];
        const RailVehicle rv = std::size_t(c) < def.railVehicles.size() ? def.railVehicles[std::size_t(c)] : RailVehicle{};
        const CarDef* cd = std::size_t(c) < def.cars.size() ? &def.cars[std::size_t(c)] : nullptr;
        const double centre = cd ? p.frontAxle - cd->frontAxle : 0.5 * (p.frontAxle + p.rearAxle);
        const bool first = c == 0 || std::size_t(c - 1) >= def.railVehicles.size() || !def.railVehicles[std::size_t(c - 1)].articulated;
        const int n = railAxles(rv, centre, cd ? cd->length : 20.0, p.frontAxle, p.rearAxle, first, ax);
        for (int i = 0; i < n; ++i) in.axles[std::size_t(in.axleCount++)] = float(dir * (ax[std::size_t(i)] - x0)), load += rv.axleLoad / 14.3;
    }
    in.axleLoad = in.axleCount ? load / in.axleCount : 1.0;
    in.tail = dir > 0 ? std::min(t.cars[std::size_t(cars - 1)].frontAxle, t.cars[std::size_t(cars - 1)].rearAxle) - x0
                      : x0 - std::max(t.cars[std::size_t(cars - 1)].frontAxle, t.cars[std::size_t(cars - 1)].rearAxle);
    in.level = 1.0;
    const phx::SoundAnchor at{-1, point + np.Y * 0.2};
    if (!track_.voice) {
        track_.voice = std::make_shared<RailVoice>(kRate, 0xA511E9B3u ^ std::uint32_t(cars * 7919));
        track_.voice->isTrack = true;
        track_.voice->post(in);
        RailThread::get().add(track_.voice);
        std::shared_ptr<RailVoice> v = track_.voice;
        track_.stream = audio_.playStream(kRate, [v](std::span<std::int16_t> out) { v->take(out); }, at, kRadius, settings_.volume * kRailStreamGain);
    } else {
        track_.voice->post(in);
        audio_.setAnchor(track_.stream, at);
    }
}

void RailNoiseCars::dropTrack() { drop(track_); }

void RailNoiseCars::stop() {
    for (Car& c : cars_) drop(c);
    cars_.clear();
    dropTrack();
}

} // namespace ots
