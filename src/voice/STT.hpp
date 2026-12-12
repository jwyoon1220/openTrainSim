#pragma once
// Speech recognition for the radio (whisper.cpp, Korean). Runs on a worker thread; each request
// carries the words the current radio procedure expects as the initial prompt, which steers
// the recogniser towards the phrases that can come next.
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

struct whisper_context;

namespace ots::voice {

struct STTSettings {
    std::filesystem::path model; // ggml model (e.g. ggml-large-v3-turbo-q5_0.bin)
    std::string language = "ko";
    int threads = 4;
    bool gpu = true;
    int beam = 3;           // beam search width (1: greedy)
    bool fitContext = true; // encode only the clip's length, not whisper's 30 s window
};
STTSettings defaultSttSettings(); // the first ggml-*.bin in data/voice

struct STTResult {
    std::string text;
    double seconds = 0.0; // recognition time
};

class STT {
public:
    ~STT();
    static Expected<std::unique_ptr<STT>> start(const STTSettings& settings);
    // 16 kHz mono samples (-1..1); `prompt`: expected vocabulary.
    void recognise(std::vector<float> samples16k, std::string prompt);
    std::optional<STTResult> poll();
    // On this thread (tests).
    STTResult recogniseNow(std::span<const float> samples16k, const std::string& prompt);

private:
    STT() = default;
    void run();
    ::whisper_context* ctx_ = nullptr;
    STTSettings s_;
    phx::kernel::ServiceThread worker_; // a registered service thread (docs/engine-kernel.md 6.7)
    std::mutex m_, run_;
    std::condition_variable cv_;
    std::deque<std::pair<std::vector<float>, std::string>> todo_;
    std::deque<STTResult> done_;
    bool quit_ = false;
};

// Speech segment of a recording: leading / trailing silence removed (energy VAD with a noise
// floor estimate); empty when nothing was said.
std::vector<float> trimSilence(std::span<const float> samples, int rate);
std::vector<float> resample(std::span<const float> in, int from, int to);

} // namespace ots::voice
