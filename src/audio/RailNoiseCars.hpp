#pragma once
// The generated running sound (audio/RailNoise) of a train's cars on the audio system: a stream
// per car on its frame, for the cars nearest the listener.
//
// Threads: the synthesis is the costly part (a wheel/rail model per axle), so it has a thread of
// its own (role Audio, "audio.rail"): it renders each car ~50 ms ahead into a ring buffer. The
// audio thread's stream callback only copies from the ring (it holds the audio system's lock, which
// the game thread waits on each frame), and the game thread only hands the synthesis its next
// inputs. Behind (too much to synthesise), a car falls silent for a moment; nothing else waits.
#include "audio/RailNoise.hpp"

#include "phx/audio/AudioSystem.hpp"

#include <glm/glm.hpp>

#include <memory>
#include <vector>

namespace ots {

class TrainSim;

struct RailNoiseSettings {
    bool enabled = true;        // [sound] railSynthesis: the cars' running sound generated (else openBVE's run samples)
    double jointSpacing = 25.0; // [sound] railJoints: m between rail joints (0: welded, no joints)
    double volume = 1.0;        // [sound] railVolume
};

// A train's cars, each with its generated running sound on its own audio frame.
class RailNoiseCars {
public:
    RailNoiseCars(phx::AudioSystem& audio, const RailNoiseSettings& settings) : audio_(audio), settings_(settings) {}
    ~RailNoiseCars() { stop(); }
    RailNoiseCars(const RailNoiseCars&) = delete;
    RailNoiseCars& operator=(const RailNoiseCars&) = delete;
    // Once per frame, under the audio system's lock: the cars' frames are frameBase + car;
    // interiorCar: the car the listener is in (-1: outside). torque, brake: 0..1.
    void update(const TrainSim& t, int frameBase, int cars, const glm::dvec3& listener, int interiorCar, double torque, double brake);
    void stop();

private:
    struct Car {
        std::shared_ptr<struct RailVoice> voice; // (null: not synthesised now — far, or not among the nearest)
        phx::SoundId stream = 0;
    };
    void drop(Car& c);
    void updateTrack(const TrainSim& t, int cars, const glm::dvec3& listener, int interiorCar);
    void dropTrack();
    Car track_; // the track by the listener (TrackSound: the rail's singing, the wake)
    phx::AudioSystem& audio_;
    RailNoiseSettings settings_;
    std::vector<Car> cars_;
};

} // namespace ots
