#pragma once
// Frame profiler of the game thread: time per stage of the frame (smoothed) and a history of
// whole-frame times for the graph. Stages are charged with lap(): the time since the previous
// lap (or beginFrame) goes to the named stage. The render thread's stages (record, submit,
// pace) are timed there and charged here by the game thread afterwards (charge()). Used by the
// game thread only.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "phx/profile/Profiler.hpp"
#include "util/Trace.hpp"

namespace ots {

// Pace = the frame limiter's sleep (vsync), Wait = blocked on the GPU / the swapchain: both
// idle time, not counted as CPU work.
enum class CPUStage : std::uint8_t { Input, Simulation, Sound, Hud, Pace, Wait, Streaming, Gather, Build, Record, Submit };
inline constexpr std::size_t kCpuStages = 11;
inline constexpr std::array<std::string_view, kCpuStages> kCpuStageNames{"input", "sim", "sound", "hud", "pace", "wait",
                                                                         "stream", "gather", "build", "record", "submit"};
[[nodiscard]] constexpr bool isIdle(CPUStage s) { return s == CPUStage::Pace || s == CPUStage::Wait; }

class FrameProfiler {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kHistory = 240;

    // Ends the previous frame (its total goes into the history) and starts the next one.
    void beginFrame() {
        const auto now = Clock::now();
        if (started_) {
            const float frame = ms(now - frameStart_);
            history_[head_] = frame;
            head_ = (head_ + 1) % kHistory;
            count_ = std::min(count_ + 1, kHistory);
            frameMs_ += (frame - frameMs_) * kSmoothing;
            if (phx::profile::mode() != PHX_PROFILE_OFF) phx::profile::frame(frameNumber_, ns(frameStart_), ns(now) - ns(frameStart_));
            ++frameNumber_;
            for (std::size_t i = 0; i < kCpuStages; ++i) smoothed_[i] += (current_[i] - smoothed_[i]) * kSmoothing;
        }
        current_ = {};
        started_ = true;
        frameStart_ = last_ = now;
    }
    // Charges the time since the previous lap to `stage` (ignored before the first frame).
    void lap(CPUStage stage) {
        const auto now = Clock::now();
        if (started_) current_[std::size_t(stage)] += ms(now - last_);
        if (started_ && phx::profile::mode() != PHX_PROFILE_OFF) phx::profile::span(stageName(stage), ns(last_), ns(now) - ns(last_));
        if (trace_ && started_) trace_->add(kCpuStageNames[std::size_t(stage)], TraceWriter::Main, trace_->us(last_), trace_->us(now) - trace_->us(last_));
        last_ = now;
    }
    // A stage another thread ran from `from` to `to` (the render thread's): charged to this frame
    // without moving the lap clock.
    void charge(CPUStage stage, Clock::time_point from, Clock::time_point to) {
        if (!started_ || to <= from) return;
        current_[std::size_t(stage)] += ms(to - from);
        if (phx::profile::mode() != PHX_PROFILE_OFF) phx::profile::span(stageName(stage), ns(from), ns(to) - ns(from));
        if (trace_) trace_->add(kCpuStageNames[std::size_t(stage)], TraceWriter::Render, trace_->us(from), trace_->us(to) - trace_->us(from));
    }
    // Every lap also goes to the trace (null: off).
    void setTrace(TraceWriter* t) { trace_ = t; }
    [[nodiscard]] TraceWriter* trace() const { return trace_; }
    [[nodiscard]] Clock::time_point frameStart() const { return frameStart_; }

    [[nodiscard]] float stageMs(CPUStage s) const { return smoothed_[std::size_t(s)]; }
    [[nodiscard]] float frameMs() const { return frameMs_; }
    [[nodiscard]] std::size_t samples() const { return count_; }
    // i-th recorded frame time (ms), oldest first, i < samples().
    [[nodiscard]] float history(std::size_t i) const { return history_[(head_ + kHistory - count_ + i) % kHistory]; }
    [[nodiscard]] float worstMs() const {
        float w = 0.0f;
        for (std::size_t i = 0; i < count_; ++i) w = std::max(w, history(i));
        return w;
    }
    // The 99th-percentile frame time over the history ("1% low").
    [[nodiscard]] float p99Ms() const {
        if (count_ == 0) return 0.0f;
        std::array<float, kHistory> v{};
        for (std::size_t i = 0; i < count_; ++i) v[i] = history(i);
        const auto k = std::size_t(0.99 * double(count_ - 1));
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(k), v.begin() + std::ptrdiff_t(count_));
        return v[k];
    }

private:
    static std::uint64_t ns(Clock::time_point t) { return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count()); }
    static std::uint32_t stageName(CPUStage s) { // interned once: "frame.<stage>"
        static const auto ids = [] {
            std::array<std::uint32_t, kCpuStages> a{};
            for (std::size_t i = 0; i < kCpuStages; ++i) a[i] = phx::profile::intern(("frame." + std::string(kCpuStageNames[i])).c_str());
            return a;
        }();
        return ids[std::size_t(s)];
    }
    std::uint64_t frameNumber_ = 0;

    static constexpr float kSmoothing = 0.05f; // ~20 frames
    static float ms(Clock::duration d) { return std::chrono::duration<float, std::milli>(d).count(); }
    Clock::time_point frameStart_{}, last_{};
    bool started_ = false;
    std::array<float, kCpuStages> current_{}, smoothed_{};
    std::array<float, kHistory> history_{};
    std::size_t head_ = 0, count_ = 0;
    float frameMs_ = 0.0f;
    TraceWriter* trace_ = nullptr;
};

} // namespace ots
