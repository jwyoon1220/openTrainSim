#pragma once
#include <array>
#include "util/Profiler.hpp"
// Scripted runs (--frames N): frame times after a warm-up, progress lines, and the summary
// (smoke test and benchmark lines) at the end.
#include "render/Renderer.hpp"

#include <chrono>
#include <vector>

namespace ots {

class FrameBenchmark {
public:
    explicit FrameBenchmark(long frames);
    // After each rendered frame.
    void frameDone(long frame, const Renderer& renderer, const Simulation& sim);
    void report(const Renderer& renderer) const;

private:
    long frames_, warmup_;
    std::vector<double> frameMs_;
    double cpuMs_ = 0.0, gpuMs_ = 0.0;
    std::array<double, kCpuStages> stageMs_{}; // summed per stage (smoothed by the profiler)
    std::array<double, kGpuPassNames.size()> passMs_{}; // summed per GPU pass (smoothed timestamps)
    std::chrono::steady_clock::time_point prev_ = std::chrono::steady_clock::now();
};

} // namespace ots
