#include "render/VideoCapture.hpp"
#include "phx/kernel/ThreadManager.hpp"
#include "phx/core/Log.hpp"
#include "phx/profile/Profiler.hpp"
#include <algorithm>
#include <cstring>
#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace ots {
VideoCapture::VideoCapture(std::filesystem::path path, unsigned width, unsigned height, unsigned fps)
    : path_(std::move(path)), width_(width), height_(height), fps_(fps), thread_([this] { run(); }) {}
VideoCapture::~VideoCapture() {
    { std::lock_guard lock(mutex_); quit_ = true; }
    cv_.notify_one();
    thread_.join();
    if (dropped_) phx::log::warn("Video: {} frames dropped from encoder queue", dropped_);
}
bool VideoCapture::due() const {
    auto index = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_).count() * fps_ / 1000;
    return lastIndex_ == UINT64_MAX || std::uint64_t(index) > lastIndex_;
}
void VideoCapture::submit(const void* rgba) {
    auto index = std::uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_).count() * fps_ / 1000);
    if (lastIndex_ != UINT64_MAX && index <= lastIndex_) return;
    lastIndex_ = index;
    std::lock_guard lock(mutex_);
    if (failed_ || queue_.size() >= 6) { ++dropped_; return; }
    Frame f{{}, index};
    f.pixels.resize(std::size_t(width_) * height_ * 4);
    std::memcpy(f.pixels.data(), rgba, f.pixels.size());
    queue_.push_back(std::move(f));
    cv_.notify_one();
}
void VideoCapture::run() {
    phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::Service, "video-encoder");
#ifndef _WIN32
    sigset_t signals; sigemptyset(&signals); sigaddset(&signals, SIGPIPE); pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    int pipefd[2]; pid_t pid = -1;
    if (pipe(pipefd) == 0) {
        posix_spawn_file_actions_t actions; posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, pipefd[0], STDIN_FILENO);
        posix_spawn_file_actions_addclose(&actions, pipefd[0]);
        posix_spawn_file_actions_addclose(&actions, pipefd[1]);
        std::string size = std::to_string(width_) + "x" + std::to_string(height_), output = path_.string(), fps = std::to_string(fps_);
        const char* args[] = {"ffmpeg", "-hide_banner", "-loglevel", "warning", "-y", "-f", "rawvideo", "-pixel_format", "rgba", "-video_size", size.c_str(), "-framerate", fps.c_str(), "-i", "pipe:0", "-an", "-c:v", "h264_nvenc", "-preset", "p5", "-cq", "20", "-pix_fmt", "yuv420p", "-movflags", "+faststart", output.c_str(), nullptr};
        int err = posix_spawnp(&pid, "ffmpeg", &actions, nullptr, const_cast<char* const*>(args), environ);
        posix_spawn_file_actions_destroy(&actions); close(pipefd[0]);
        if (err) { close(pipefd[1]); pid = -1; phx::log::error("Video: cannot start ffmpeg: {}", err); }
    } else phx::log::error("Video: cannot create encoder pipe");
    if (pid > 0) {
        phx::log::info("Video: NVENC recording {} ({}x{}, {} fps)", path_.string(), width_, height_, fps_);
        std::uint64_t next = 0; std::vector<std::uint8_t> previous;
        auto writeFrame = [&](const std::vector<std::uint8_t>& data) {
            std::size_t off = 0;
            while (off < data.size()) { auto n = write(pipefd[1], data.data() + off, data.size() - off); if (n < 0 && errno == EINTR) continue; if (n <= 0) return false; off += std::size_t(n); }
            return true;
        };
        bool ok = true;
        for (;;) {
            Frame frame;
            { std::unique_lock lock(mutex_); cv_.wait(lock, [&] { return quit_ || !queue_.empty(); });
              if (queue_.empty()) break;
              frame = std::move(queue_.front());
              queue_.pop_front(); }
            PHX_PROFILE_SCOPE("VideoCapture::encode");
            if (previous.empty()) next = frame.index;
            while (next < frame.index && ok) { ok = writeFrame(previous); ++next; }
            if (ok) ok = writeFrame(frame.pixels);
            next = frame.index + 1; previous = std::move(frame.pixels);
            if (!ok) break;
        }
        close(pipefd[1]); int status = 0; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (!ok || !WIFEXITED(status) || WEXITSTATUS(status) != 0) phx::log::error("Video: ffmpeg encoding failed");
        else phx::log::info("Video: saved {}", path_.string());
    }
#else
    phx::log::error("Video: recording is currently supported on Linux only");
#endif
    { std::lock_guard lock(mutex_); failed_ = true; queue_.clear(); }
    phx::kernel::ThreadManager::get().unregisterCurrent();
}
}
