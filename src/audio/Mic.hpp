#pragma once
// Microphone for the radio (OpenAL capture, 16 kHz mono): recording while push-to-talk is held.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ots {

class Mic {
public:
    ~Mic();
    // Opens the default capture device; null without one.
    static std::unique_ptr<Mic> open(int rate = 16000);
    void start();                  // PTT down
    std::vector<float> stop();     // PTT up: what was recorded
    void update();                 // collect samples (once per frame)
    std::vector<float> takeNew();  // samples since the last call (voice chat), kept for stop()
    [[nodiscard]] bool recording() const { return recording_; }
    [[nodiscard]] float level() const { return level_; } // recent peak, 0..1 (HUD meter)
    [[nodiscard]] const std::string& name() const { return name_; }

private:
    Mic() = default;
    void* device_ = nullptr;
    int rate_ = 16000;
    bool recording_ = false;
    float level_ = 0.0f;
    std::vector<float> buffer_;
    std::vector<std::int16_t> capture_; // reused every update: no allocation per frame
    std::size_t taken_ = 0;
    std::string name_;
};

} // namespace ots
