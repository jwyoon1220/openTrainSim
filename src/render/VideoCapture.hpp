#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace ots {
// Bounded producer/consumer queue. The render thread never waits for the encoder.
class VideoCapture {
public:
    VideoCapture(std::filesystem::path path, unsigned width, unsigned height, unsigned fps);
    ~VideoCapture();
    VideoCapture(const VideoCapture&) = delete;
    VideoCapture& operator=(const VideoCapture&) = delete;
    bool due() const;
    void submit(const void* rgba);
    unsigned width() const { return width_; }
    unsigned height() const { return height_; }
private:
    struct Frame { std::vector<std::uint8_t> pixels; std::uint64_t index; };
    void run();
    std::filesystem::path path_;
    unsigned width_, height_, fps_;
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    std::uint64_t lastIndex_ = UINT64_MAX, dropped_ = 0;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Frame> queue_;
    bool quit_ = false, failed_ = false;
    std::thread thread_;
};
}
