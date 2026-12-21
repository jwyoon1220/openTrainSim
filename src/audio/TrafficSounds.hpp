#pragma once
// Sounds of the AI trains near the listener (docs/traffic.md "소리"): each from its own train's
// sound.cfg / train.dat, as the player's train has them (audio/TrainSounds) but only what is heard
// from outside — running (run), the motor (train.dat motor tables), doors, brake release and the
// brake shoes. The nearest few trains within hearing get a slot: a block of sound frames, one per
// car, that the sounds ride on.
#include "audio/RailNoiseCars.hpp"
#include "audio/SoundCFG.hpp"
#include "phx/audio/AudioSystem.hpp"

#include <glm/glm.hpp>

#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <vector>

namespace ots {

class Simulation;
class TrainSim;

class TrafficSounds {
public:
    explicit TrafficSounds(phx::AudioSystem& audio) : audio_(audio) {}
    ~TrafficSounds();
    TrafficSounds(const TrafficSounds&) = delete;
    TrafficSounds& operator=(const TrafficSounds&) = delete;

    static constexpr int kSlots = 8;        // trains heard at once
    static constexpr int kCars = 48;        // cars of a train with a sound frame (a KTX has 37: all of a train is heard going by)
    static constexpr double kHearing = 800.0; // m from the listener (its nearest end): a train is heard coming and going

    // After the player's frames are in `frames` (from `base` on): this frame's AI trains' frames
    // appended, their sounds started, set and stopped.
    void update(const Simulation& sim, double dt, const glm::dvec3& listener, std::vector<phx::AudioFrame>& frames);
    // The cars' running sound generated (RailNoise) instead of the run samples.
    void setRailNoise(const RailNoiseSettings& s) { rail_ = s; }

private:
    struct Set { // one train folder's sounds
        TrainSoundFiles files;
        std::map<int, phx::SoundBufferId> motor;
        phx::SoundBufferId run = -1, doorOpenL = -1, doorOpenR = -1, doorCloseL = -1, doorCloseR = -1, release = -1, shoe = -1;
        double maxMotorAcceleration = 1.0;
    };
    struct Car {
        phx::SoundId run = 0;
        std::array<phx::SoundId, 4> motor{};
        std::array<phx::SoundBufferId, 4> motorBuffer{-1, -1, -1, -1};
        int motorDir = 0;
    };
    struct Slot {
        int train = -1; // index in Simulation::traffic, -1: free
        std::vector<Car> cars;
        bool left = false, right = false;
        int brake = 0;
        double speed = 0.0;
        std::unique_ptr<RailNoiseCars> rail; // (the generated running sound)
    };
    const Set& setOf(const TrainSim& t);
    void release(Slot& s);
    void sound(Slot& s, int slot, const TrainSim& t, double dt);
    [[nodiscard]] phx::SoundId play(phx::SoundBufferId b, int frame, glm::dvec3 offset, double radius, double pitch, double gain, bool looped);

    phx::AudioSystem& audio_;
    std::map<std::filesystem::path, Set> sets_;
    std::array<Slot, kSlots> slots_;
    std::vector<std::pair<double, int>> nearest_;
    int base_ = 0; // the first frame of slot 0
    RailNoiseSettings rail_{.enabled = false};
    glm::dvec3 listener_{0.0};
};

} // namespace ots
