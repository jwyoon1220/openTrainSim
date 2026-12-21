#pragma once
// The game's sound: the player train's and route's sounds (TrainSounds, openBVE rules) and
// one-shot requests from other systems (3D cab clicks), played through the engine's audio output
// (phx::AudioSystem). The game only starts it, forwards a few commands and updates it per frame.
#include "audio/RailNoiseCars.hpp"
#include <glm/vec3.hpp>

#include <filesystem>
#include <functional>
#include <span>
#include <memory>
#include <string>
#include <vector>

namespace phx {
class AudioSystem;
struct AudioFrame;
} // namespace phx

namespace ots {

class TrainSounds;
class TrafficSounds;
class AcousticMap;
class Ambience;
class Simulation;
class ObjectLibrary;

struct SoundSettings {
    bool enabled = true;
    int voices = 64;      // 8..256
    double volume = 1.0;  // master, 0..4
    // VVVF preset (audio/VVVF.hpp): empty = <train folder>/vvvf.json if present, "none" = off.
    std::filesystem::path vvvf;
    double doppler = 1.0;   // 0: no Doppler shift
    double cabMuffle = 0.3; // high frequencies of outside sounds in a closed cab (1: not muffled)
    bool reverb = true;     // the space's reverb (tunnels, stations)
    RailNoiseSettings rail; // the cars' running sound, generated (audio/RailNoise)
    bool ambience = true;         // the place's sound: wind, rain, leaves, birds (audio/Ambience)
    double ambienceVolume = 1.0;
};

// Listener (camera) in world coordinates.
struct SoundListener {
    glm::dvec3 position{0.0}, right{1, 0, 0}, up{0, 1, 0}, forward{0, 0, 1};
    bool interior = true;
};

class SoundManager {
public:
    SoundManager();
    ~SoundManager();
    SoundManager(const SoundManager&) = delete;
    SoundManager& operator=(const SoundManager&) = delete;

    // Opens the audio device and loads the player train's sounds. False = no sound (the other
    // calls are then no-ops).
    bool start(const SoundSettings& settings, const Simulation& sim, const ObjectLibrary* lib = nullptr);
    [[nodiscard]] bool available() const;

    void hornMusic();  // openBVE HORN_MUSIC (toggle)
    bool toggleMute(); // returns the new muted state
    // A one-shot sound attached to a car (car coordinates), e.g. a cab switch click.
    void playOnCar(const std::filesystem::path& file, int car, const glm::dvec3& position, double pitch = 1.0, double volume = 1.0,
                   double radius = 2.0);

    // A radio transmission (already filtered), heard from the cab loudspeaker; queued after the
    // one playing.
    void playRadio(std::vector<short> pcm, int rate);
    // A sound at a place in the world (engine coordinates): a platform's announcement.
    void playAt(const std::filesystem::path& file, const glm::dvec3& position, double volume = 1.0, double radius = 30.0);
    [[nodiscard]] bool radioBusy() const { return !radioQueue_.empty(); }
    // Live radio (voice chat): `fill` is read continuously from the cab loudspeaker.
    void startLiveRadio(std::function<void(std::span<short>)> fill, int rate);

    // The weather the ambience follows (wind, rain, snow): as the renderer shows it.
    // `wind`: m/s at the clouds' height (render Weather::wind), `rain`, `snow`: 0..1, `month`: the
    // sky's date (1..12; 0 not known): the season of the birds and insects.
    void setWeather(double wind, double rain, double snow, int month = 0) { wind_ = wind, rain_ = rain, snow_ = snow, month_ = month; }

    // Once per frame after the simulation step. `dt` is real time; the train sounds advance by
    // simulation time (paused / time factor).
    void update(Simulation& sim, double dt, const SoundListener& listener);

    // "sound N playing, M audible[, VVVF ...]" for the HUD; empty without sound.
    [[nodiscard]] std::string status() const;

private:
    std::unique_ptr<phx::AudioSystem> audio_;
    std::unique_ptr<TrainSounds> train_;
    std::unique_ptr<TrafficSounds> traffic_; // the AI trains near the listener
    std::unique_ptr<RailNoiseCars> playerRail_; // the player's cars' generated running sound
    std::unique_ptr<AcousticMap> acoustics_;
    std::unique_ptr<AcousticMap> places_; // (tunnels for the ambience, with or without reverb)
    std::unique_ptr<Ambience> ambience_;
    double wind_ = 8.0, rain_ = 0.0, snow_ = 0.0;
    int month_ = 0;
    int driverCar_ = 0;
    std::vector<phx::AudioFrame> frames_; // car poses, per frame
    std::vector<std::vector<short>> radioQueue_;
    std::size_t radioPos_ = 0;
    unsigned radioStream_ = 0;
};

} // namespace ots
