#pragma once
// Speech for the radio: the dispatcher's lines are synthesised (sherpa-onnx with the
// Supertonic-3 model, Korean) on a worker thread, cached on disk by text, and passed through a
// radio filter. A recording `<clips>/<text>.wav` (punctuation removed) replaces the synthesis.
//
// sherpa-onnx is loaded at run time (libsherpa-onnx-c-api): without it, or without the model,
// the radio stays text only. tools/FetchVoice.sh downloads both into data/voice/.
#include "phx/core/Types.hpp"
#include "util/Expected.hpp"

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include "phx/kernel/ThreadManager.hpp"

#include <thread>
#include <vector>

namespace ots::voice {

using namespace phx;

struct PCM {
    std::vector<float> samples; // mono, -1..1
    int sampleRate = 0;
};

struct TTSSettings {
    std::filesystem::path library;  // libsherpa-onnx-c-api.so / sherpa-onnx-c-api.dll
    std::filesystem::path model;    // folder of the Supertonic model
    std::filesystem::path clips;    // recordings that replace the synthesis
    std::filesystem::path cache;    // synthesised lines (empty: no cache)
    std::string lang = "ko";
    float speed = 1.05f;            // radio speech is brisk
    int steps = 5;                  // flow-matching steps (quality ↔ time)
    int threads = 2;
};
// Settings with the default locations (data/voice next to the executable or the source tree).
TTSSettings defaultTtsSettings();

class TTS {
public:
    ~TTS();
    static Expected<std::unique_ptr<TTS>> start(const TTSSettings& settings);
    // Queues a line; the result arrives through poll() in order.
    void say(std::string text);
    // Finished lines (synthesised or recorded, not yet filtered).
    std::optional<PCM> poll();
    // Synthesises now on this thread (tests, warm-up).
    Expected<PCM> synthesise(const std::string& text);
    [[nodiscard]] int sampleRate() const { return rate_; }
    double lastSeconds = 0.0; // synthesis time of the last line

private:
    TTS() = default;
    void run();
    std::optional<PCM> fromClip(const std::string& text) const;
    std::optional<PCM> fromCache(const std::string& text) const;
    void toCache(const std::string& text, const PCM& p) const;
    TTSSettings s_;
    void* lib_ = nullptr;
    const void* tts_ = nullptr;
    int rate_ = 0;
    // resolved functions
    struct Api;
    std::unique_ptr<Api> api_;
    phx::kernel::ServiceThread worker_; // a registered service thread (docs/engine-kernel.md 6.7)
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::string> todo_;
    std::deque<PCM> done_;
    bool quit_ = false;
};

// Radio transmission: resampled to `outRate`, 300–3400 Hz band, soft saturation, a little
// noise, key-up click, roger beep and squelch tail; levelled to a fixed loudness.
std::vector<std::int16_t> radioTransmission(const PCM& voice, int outRate, u32 seed = 1);

// WAV (16-bit PCM or 32-bit float, mono or stereo → mono).
Expected<PCM> readWav(const std::filesystem::path& file);
bool writeWav(const std::filesystem::path& file, std::span<const std::int16_t> samples, int rate);

} // namespace ots::voice
