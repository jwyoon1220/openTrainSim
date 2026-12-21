#include "audio/TrafficSounds.hpp"

#include "phx/core/Log.hpp"
#include "phx/profile/Profiler.hpp"
#include "sim/World.hpp"

#include <algorithm>
#include <cmath>

namespace ots {

namespace {
constexpr double kMedium = 10.0, kSmall = 5.0; // openBVE SoundCfgParser radii
} // namespace

TrafficSounds::~TrafficSounds() {
    for (Slot& s : slots_) release(s);
}

const TrafficSounds::Set& TrafficSounds::setOf(const TrainSim& t) {
    const TrainDef& def = t.def();
    if (const auto it = sets_.find(def.folder); it != sets_.end()) return it->second;
    Set& s = sets_[def.folder];
    if (!loadTrainSounds(def.folder, s.files)) phx::log::info("sound: AI train {}: no sound.cfg / default sounds", def.folder.string());
    auto buf = [&](const std::filesystem::path& p) { return p.empty() ? phx::SoundBufferId(-1) : audio_.load(p); };
    if (!s.files.run.empty()) s.run = buf(s.files.run.begin()->second); // (the route's run sound index: the first)
    for (const auto& [k, p] : s.files.motor) s.motor[k] = buf(p);
    s.doorOpenL = buf(s.files.doorOpenLeft), s.doorOpenR = buf(s.files.doorOpenRight);
    s.doorCloseL = buf(s.files.doorCloseLeft), s.doorCloseR = buf(s.files.doorCloseRight);
    s.release = buf(!s.files.bcRelease.empty() ? s.files.bcRelease : s.files.bcReleaseHigh);
    s.shoe = buf(s.files.shoe);
    s.maxMotorAcceleration = 0.0;
    for (const AccelerationCurve& c : def.spec.power) s.maxMotorAcceleration = std::max(s.maxMotorAcceleration, c.at(0.0));
    if (s.maxMotorAcceleration <= 0.0) s.maxMotorAcceleration = 1.0;
    return s;
}

phx::SoundId TrafficSounds::play(phx::SoundBufferId b, int frame, glm::dvec3 offset, double radius, double pitch, double gain, bool looped) {
    return b < 0 ? 0 : audio_.play(b, {frame, offset}, radius, pitch, gain, looped);
}

void TrafficSounds::release(Slot& s) {
    for (Car& c : s.cars) {
        audio_.stop(c.run);
        for (const phx::SoundId m : c.motor) audio_.stop(m);
    }
    s = Slot{};
}

void TrafficSounds::update(const Simulation& sim, double dt, const glm::dvec3& listener, std::vector<phx::AudioFrame>& frames) {
    PHX_PROFILE_SCOPE("TrafficSounds::update");
    base_ = int(frames.size());
    listener_ = listener;
    frames.resize(std::size_t(base_ + kSlots * kCars), phx::AudioFrame{glm::dvec3(1e7)});
    // the nearest trains within hearing
    auto& near = nearest_;
    near.clear();
    for (std::size_t i = 0; i < sim.traffic.size(); ++i) {
        const TrafficTrain& tt = sim.traffic[i];
        if (!tt.active() || tt.train().cars.empty()) continue;
        const double d = glm::length(tt.train().cars[tt.train().cars.size() / 2].position - listener) - 0.5 * tt.train().length();
        if (d < kHearing) near.emplace_back(d, int(i));
    }
    std::ranges::partial_sort(near, near.begin() + std::min(near.size(), std::size_t(kSlots)));
    if (near.size() > std::size_t(kSlots)) near.resize(std::size_t(kSlots));
    // slots of trains no longer near: their loops stop
    for (Slot& s : slots_)
        if (s.train >= 0 && std::ranges::none_of(near, [&](const auto& n) { return n.second == s.train; })) release(s);
    for (const auto& [d, ti] : near) {
        auto it = std::ranges::find(slots_, ti, &Slot::train);
        if (it == slots_.end()) {
            it = std::ranges::find(slots_, -1, &Slot::train);
            if (it == slots_.end()) continue;
            const TrainSim& t = sim.traffic[std::size_t(ti)].train();
            it->train = ti, it->left = t.leftDoorsTarget, it->right = t.rightDoorsTarget, it->brake = t.brakeActual, it->speed = std::abs(t.speed);
        }
        const int slot = int(it - slots_.begin());
        const TrainSim& t = sim.traffic[std::size_t(ti)].train();
        for (std::size_t c = 0; c < t.cars.size() && c < std::size_t(kCars); ++c)
            frames[std::size_t(base_ + slot * kCars) + c] = {t.cars[c].position, t.cars[c].X, t.cars[c].Y, t.cars[c].Z};
        sound(*it, slot, t, dt);
    }
}

// as TrainSounds::updateRun / updateMotor / updateEvents (openBVE), for a train heard from outside
void TrafficSounds::sound(Slot& s, int slot, const TrainSim& t, double dt) {
    (void)dt;
    const Set& set = setOf(t);
    const TrainDef& def = t.def();
    const int cars = std::min(int(t.cars.size()), kCars);
    s.cars.resize(std::size_t(cars));
    auto frame = [&](int c) { return base_ + slot * kCars + c; };
    const double spd = std::abs(t.speed);
    // running: every car — generated (RailNoise: joints, rolling, air, gears, squeal, brakes) or
    // the train's run sample
    if (rail_.enabled) {
        if (!s.rail) s.rail = std::make_unique<RailNoiseCars>(audio_, rail_);
        const double torque = std::clamp(t.motorAcceleration / set.maxMotorAcceleration, 0.0, 1.0);
        const double brake = std::clamp(t.brakeCylinder / std::max(1.0, def.spec.bcServiceMax), 0.0, 1.0);
        s.rail->update(t, frame(0), cars, listener_, -1, torque, brake);
    }
    const double pitch = spd * 0.04, gain = spd < 2.77777777777778 ? 0.36 * spd : 1.0;
    for (int c = 0; c < cars && !rail_.enabled; ++c) {
        Car& car = s.cars[std::size_t(c)];
        if (audio_.playing(car.run)) {
            if (pitch > 0.01 && gain > 0.001) audio_.set(car.run, pitch, gain);
            else audio_.stop(car.run), car.run = 0;
        } else if (pitch > 0.02 && gain > 0.01) {
            car.run = play(set.run, frame(c), {0, 0, 0}, kMedium, pitch, gain, true);
        }
    }
    // the motors (train.dat tables, 18 rows per m/s)
    const int idx = int(std::lround(spd * 18.0));
    int ndir = 0;
    double ratio = 0.0;
    if (t.motorAcceleration > 1e-4) ndir = 1, ratio = t.motorAcceleration / set.maxMotorAcceleration;
    else if (t.brakeCylinder > 1.0 && spd > 0.01 && t.powerActual == 0) ndir = -1, ratio = t.brakeCylinder / std::max(1.0, def.spec.bcServiceMax);
    ratio = std::pow(std::clamp(ratio, 0.0, 1.0), 0.25);
    for (int c = 0; c < cars; ++c) {
        if (std::size_t(c) >= def.cars.size() || !def.cars[std::size_t(c)].motor) continue;
        Car& car = s.cars[std::size_t(c)];
        for (int h = 0; h < 2; ++h) {
            if (car.motorDir > 0 && ndir <= 0) audio_.stop(car.motor[std::size_t(h)]), car.motor[std::size_t(h)] = 0, car.motorBuffer[std::size_t(h)] = -1;
            if (car.motorDir < 0 && ndir >= 0) audio_.stop(car.motor[std::size_t(h + 2)]), car.motor[std::size_t(h + 2)] = 0, car.motorBuffer[std::size_t(h + 2)] = -1;
            if (ndir == 0) continue;
            const std::size_t table = std::size_t(ndir > 0 ? h : h + 2);
            const auto& entries = def.spec.motorSound[table];
            if (entries.empty()) continue;
            const MotorSoundEntry& e = entries[std::size_t(std::min(idx, int(entries.size()) - 1))];
            const auto it = e.sound ? set.motor.find(*e.sound) : set.motor.end();
            const phx::SoundBufferId nb = it != set.motor.end() ? it->second : -1;
            if (nb != car.motorBuffer[table]) {
                audio_.stop(car.motor[table]);
                car.motorBuffer[table] = nb;
                car.motor[table] = nb >= 0 ? play(nb, frame(c), {0, 0, 0}, kMedium, e.pitch, double(e.gain) * ratio, true) : 0;
            } else if (car.motor[table]) {
                audio_.set(car.motor[table], e.pitch, double(e.gain) * ratio);
            }
        }
        car.motorDir = ndir;
    }
    // doors (each car's side), the brakes' air let out (the ends and the middle), the shoes as it stops
    const std::array<int, 3> some{0, cars / 2, cars - 1};
    if (t.leftDoorsTarget != s.left)
        for (int c = 0; c < cars; ++c) (void)play(t.leftDoorsTarget ? set.doorOpenL : set.doorCloseL, frame(c), {-1.3, 0, 0}, kSmall, 1.0, 1.0, false);
    if (t.rightDoorsTarget != s.right)
        for (int c = 0; c < cars; ++c) (void)play(t.rightDoorsTarget ? set.doorOpenR : set.doorCloseR, frame(c), {1.3, 0, 0}, kSmall, 1.0, 1.0, false);
    if (t.brakeActual < s.brake)
        for (const int c : some) (void)play(set.release, frame(c), {0, 0, 0}, kSmall, 1.0, 1.0, false);
    if (s.speed >= 1.4 && spd < 1.4 && t.brakeCylinder > 1.0)
        for (const int c : some) (void)play(set.shoe, frame(c), {0, 0, 0}, kMedium, 1.0, 1.0, false);
    s.left = t.leftDoorsTarget, s.right = t.rightDoorsTarget, s.brake = t.brakeActual, s.speed = spd;
}

} // namespace ots
