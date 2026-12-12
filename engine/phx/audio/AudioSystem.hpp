#pragma once
// 3D sound output (OpenAL). Every sound has a buffer, a radius, pitch and volume and is attached
// either to a moving frame (a vehicle: its pose is passed to update() each frame) or to a fixed
// world position. Gain is computed per frame from the listener distance (openBVE's model,
// OpenBVE/Audio/Sounds.Update.cs):
//   d < 2r : 1 - d²(4r - d) / (16 r³)      else : r / d
// with the radius halved for sounds outside the frame the listener is inside of. Only the
// loudest `voices` sounds get a real OpenAL source; the rest keep playing virtually (their play
// cursor advances) and come back seamlessly when they become audible.
//
// Acoustics (OpenAL Soft EFX, when the device has it): every voice sends to one reverb whose
// character follows setEnvironment() (open air, tunnel, station, cutting, crossfaded); sounds
// outside the frame the listener is inside of are low-passed (a closed cab), the inside frame's
// own sounds send little to the outside reverb; and a moving source is pitched by its Doppler
// shift (from how fast its distance changes).
//
// Threads: the audio thread (made by init()) does the per-frame work — virtual cursors, gains,
// voices, Doppler, the reverb, and the streams' synthesis (their fill callbacks run there).
// update() only hands it the listener and the frames. Every call locks the system; whatever a
// fill callback reads must be written under lock() too.

#include <glm/glm.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace phx {

using SoundBufferId = int;  // -1 = none
using SoundId = unsigned;   // 0 = none

struct SoundAnchor {
    int frame = -1;            // index into update()'s frames, -1 = world position
    glm::dvec3 offset{0.0};    // frame: (right, up, forward) from its origin; world: absolute
};

// A moving frame sounds can be attached to (e.g. one car of a train).
struct AudioFrame {
    glm::dvec3 position{0.0};
    glm::dvec3 X{1, 0, 0}, Y{0, 1, 0}, Z{0, 0, 1}; // right, up, forward
};

// The space around the listener (the reverb).
enum class AcousticSpace : int { Open, Tunnel, Station, Cutting, Count };

struct AudioListener {
    glm::dvec3 position{0.0};
    glm::dvec3 right{1, 0, 0}, up{0, 1, 0}, forward{0, 0, 1};
    int insideFrame = -1; // the frame the listener is inside of (cab), -1 = outside
};

class AudioSystem {
public:
    AudioSystem();
    ~AudioSystem();
    AudioSystem(const AudioSystem&) = delete;
    AudioSystem& operator=(const AudioSystem&) = delete;

    // Opens the default output device and starts the audio thread. Without a device, everything
    // below is a no-op.
    bool init(int voices = 64);
    // Run first on the audio thread (e.g. registering it with the runtime as an Audio thread).
    std::function<void()> onThreadStart;
    // Holds off the audio thread (and the other callers) while what a stream's fill reads is changed.
    [[nodiscard]] std::unique_lock<std::recursive_mutex> lock() const { return std::unique_lock(mutex_); }
    [[nodiscard]] bool available() const { return context_ != nullptr; }

    // Decodes and uploads a file (cached by path). Returns -1 if it cannot be loaded.
    SoundBufferId load(const std::filesystem::path& file);
    [[nodiscard]] double duration(SoundBufferId b) const;

    SoundId play(SoundBufferId buffer, const SoundAnchor& at, double radius, double pitch, double volume, bool looped);
    void set(SoundId s, double pitch, double volume);
    void setVolume(SoundId s, double volume);
    void stop(SoundId s);
    [[nodiscard]] bool playing(SoundId s) const;
    void stopAll();

    // Generated sound (synthesis): `fill` writes the next mono 16-bit samples at `sampleRate`.
    // It is called on the audio thread (and once per buffer here, under the lock), keeping about
    // `latency` seconds queued: what it reads is changed under lock(). Streams always own a voice
    // of their own (they are never virtual). stop() / setVolume() apply; pitch does not.
    using StreamFill = std::function<void(std::span<int16_t> samples)>;
    SoundId playStream(int sampleRate, StreamFill fill, const SoundAnchor& at, double radius, double volume, double latency = 0.08);
    // Moves a sound or stream to another anchor.
    void setAnchor(SoundId s, const SoundAnchor& at);

    // Once per frame: where the listener and the frames are (`frames` resolves frame anchors).
    // The audio thread works from the latest ones. (`dt` is unused: it keeps its own time.)
    void update(double dt, const AudioListener& listener, std::span<const AudioFrame> frames);

    // The reverb crossfades to `space` over about a second.
    void setEnvironment(AcousticSpace space);
    [[nodiscard]] AcousticSpace environment() const {
        std::lock_guard l(mutex_);
        return space_;
    }
    [[nodiscard]] bool hasEffects() const { return efx_ != nullptr; }

    // The name the desktop's mixer shows and remembers the stream's volume and mute by (set before
    // init). Without one, PipeWire falls back to the generic "Playback Stream", whose saved state
    // is shared with every unnamed stream (once muted there, this one starts muted too).
    std::string applicationName;
    std::atomic<float> masterVolume{1.0f};
    std::atomic<float> doppler{1.0f};   // 0: no Doppler shift
    std::atomic<float> cabMuffle{0.3f}; // high-frequency gain of outside sounds heard in a closed cab (1: none)
    std::atomic<bool> muted{false};
    [[nodiscard]] int activeSounds() const {
        std::lock_guard l(mutex_);
        return int(sounds_.size() + streams_.size());
    }
    [[nodiscard]] int audibleVoices() const { return audible_; }

private:
    struct Buffer {
        unsigned al = 0;
        double duration = 0.0;
    };
    struct Sound {
        SoundId id = 0;
        SoundBufferId buffer = -1;
        SoundAnchor at;
        double radius = 10.0, pitch = 1.0, volume = 1.0;
        bool looped = false, stopped = false;
        double cursor = 0.0; // seconds into the buffer (virtual playback)
        int voice = -1;      // index into voices_, -1 = virtual
        double gain = 0.0;   // this frame
        double distance = -1.0, shift = 1.0; // Doppler: last distance (-1: none), pitch factor
    };
    struct Stream {
        SoundId id = 0;
        SoundAnchor at;
        double radius = 10.0, volume = 1.0;
        bool stopped = false;
        int sampleRate = 44100;
        unsigned source = 0;
        std::vector<unsigned> buffers; // queued round-robin
        std::vector<int16_t> scratch;  // one buffer of samples
        StreamFill fill;
        double distance = -1.0, shift = 1.0;
    };
    struct Efx;
    void initEffects();
    void updateEffects(double dt);
    // A source's filters for this frame: in the listener's frame or outside it.
    void route(unsigned source, bool insideListenerFrame, bool listenerInside);
    double dopplerShift(double& lastDistance, double& shift, double distance, double dt) const;
    Sound* find(SoundId s);
    [[nodiscard]] const Sound* find(SoundId s) const;
    Stream* findStream(SoundId s);
    void refill(Stream& st);
    void destroy(Stream& st);
    void run();               // the audio thread
    void step(double dt);     // one pass of the per-frame work (under the lock)

    void* device_ = nullptr;
    void* context_ = nullptr;
    std::vector<Buffer> buffers_;
    std::unordered_map<std::string, SoundBufferId> byPath_;
    std::vector<unsigned> voices_;      // OpenAL sources
    std::vector<SoundId> voiceOwner_;   // sound currently using each voice (0 = free)
    std::vector<Sound> sounds_;
    std::vector<Stream> streams_;
    SoundId nextId_ = 1;
    std::atomic<int> audible_{0};
    // the audio thread
    mutable std::recursive_mutex mutex_;
    std::thread thread_;
    std::atomic<bool> quit_{false};
    AudioListener listener_;
    std::vector<AudioFrame> frames_;
    bool placed_ = false; // update() has given a listener
    // step()'s scratch
    std::vector<glm::vec3> rel_;
    std::vector<std::size_t> order_;
    std::vector<char> keep_;
    std::unique_ptr<Efx> efx_;
    AcousticSpace space_ = AcousticSpace::Open;
};

} // namespace phx
