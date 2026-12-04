#include "game/FrameBenchmark.hpp"

#include "phx/core/Log.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace ots {

FrameBenchmark::FrameBenchmark(long frames) : frames_(frames), warmup_(frames > 0 ? std::min<long>(300, frames / 3) : 0) {
    if (frames > 0) frameMs_.reserve(std::size_t(frames));
}

void FrameBenchmark::frameDone(long frame, const Renderer& renderer, const Simulation& sim) {
    if (frames_ <= 0) return;
    const auto now = std::chrono::steady_clock::now();
    const RenderStats& s = renderer.stats();
    if (frame >= warmup_) {
        frameMs_.push_back(std::chrono::duration<double, std::milli>(now - prev_).count());
        cpuMs_ += s.cpuMs;
        for (f32 v : s.gpuMs) gpuMs_ += v;
        for (std::size_t i = 0; i < kCpuStages; ++i) stageMs_[i] += renderer.profiler().stageMs(CPUStage(i));
    }
    prev_ = now;
    if (frame % 1500 == 0) {
        const TrainSim& t = *sim.train;
        const std::size_t line = sim.lineOf(t);
        const auto sig = sim.signalAhead();
        log::info("[frame {}] km {:.2f} {:.0f} km/h | {} {} | signal {} | textures {} ({:.0f} MB) pending {} | meshes {} loading {} | geometry {:.1f} MB | VRAM {:.0f} MB",
                  frame, t.lead() / 1000.0, std::abs(t.speed) * 3.6, line < sim.route.signalLines.size() ? sim.route.signalLines[line].name : std::string("rail 0"),
                  t.routeHeading() > 0 ? "up" : "down", sig ? std::format("{:.0f} m aspect {} {}", sig->distance, sig->aspect, sig->section < sim.route.sections.size() ? sim.route.sections[sig->section].name : sig->name) : std::string("-"),
                  s.textureCount, s.textureBytes / 1048576.0, s.texturesPending, s.meshesResident, s.meshesPending, (s.vertexBytes + s.indexBytes) / 1048576.0,
                  s.vramUsage / 1048576.0);
    }
}

void FrameBenchmark::report(const Renderer& renderer) const {
    if (frames_ <= 0) return;
    const RenderStats& s = renderer.stats();
    log::info("Smoke test: {} draws, {} instances, {} textures ({:.1f} MB BC vs {:.1f} MB RGBA8; streaming {} partial, {} full chains read), geometry {:.1f} MB, VRAM {:.0f} MB",
              s.drawCalls, s.instances, s.textureCount, s.textureBytes / 1048576.0, s.textureRawBytes / 1048576.0, s.texturesPartial, s.textureUpgrades,
              (s.vertexBytes + s.indexBytes) / 1048576.0, s.vramUsage / 1048576.0);
    if (frameMs_.empty()) return;
    const std::size_t n = frameMs_.size();
    double total = 0.0;
    for (double v : frameMs_) total += v;
    std::vector<double> sorted = frameMs_;
    std::ranges::sort(sorted);
    const double avg = total / double(n);
    const double p99 = sorted[std::min(n - 1, std::size_t(double(n) * 0.99))];
    const std::size_t hitches = std::size_t(std::ranges::count_if(frameMs_, [&](double v) { return v > std::max(33.0, avg * 3.0); }));
    log::info("Benchmark: {} | {} frames | avg {:.2f} ms ({:.1f} fps) | 1% low {:.1f} fps | worst {:.1f} ms | hitches {} | cpu {:.2f} ms | gpu {:.2f} ms | presented x{} | {}x{}",
              aaModeName(renderer.aaMode()), n, avg, 1000.0 / avg, 1000.0 / p99, sorted.back(), hitches, cpuMs_ / double(n), gpuMs_ / double(n), s.presentedPerFrame,
              renderer.extent().width, renderer.extent().height);
    std::string stages;
    for (std::size_t i = 0; i < kCpuStages; ++i) stages += std::format(" {} {:.2f}", kCpuStageNames[i], stageMs_[i] / double(n));
    log::info("Benchmark: CPU stages (ms per frame, pace and wait are idle):{}", stages);
}

} // namespace ots
