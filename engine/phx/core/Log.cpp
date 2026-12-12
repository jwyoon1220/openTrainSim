#include "phx/core/Log.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace phx::log {
namespace {
std::mutex gMutex; // the hook
const auto gStart = std::chrono::steady_clock::now();
Hook gHook = nullptr;
void* gHookUser = nullptr;

struct Line {
    Level level;
    double t;
    std::string text;
};

std::mutex gOutMutex; // stdout / stderr (the writer thread and the synchronous paths)
std::atomic<ThreadRegistrar> gRegistrar{nullptr};

void print(const Line& l) {
    static constexpr const char* kTag[] = {"DBG", "INF", "WRN", "ERR"};
    std::FILE* out = l.level >= Level::Warn ? stderr : stdout;
    std::fprintf(out, "[%9.3f %s] %.*s\n", l.t, kTag[int(l.level)], int(l.text.size()), l.text.data());
}

// The logging thread: lines are queued by whoever logs and printed here, so no thread (the
// frame loop least of all) waits on the console. Errors are printed at once, after what is
// queued (a crash right after one still shows it).
class Writer {
public:
    Writer() : thread_([this] { loop(); }) {}
    ~Writer() {
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        cv_.notify_all();
        thread_.join();
        alive_ = false;
    }
    [[nodiscard]] bool alive() const { return alive_; }
    void wake() {
        { std::lock_guard lock(mutex_); }
        cv_.notify_all();
    }
    void push(Line l) {
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(std::move(l));
        }
        cv_.notify_one();
    }
    // Everything queued printed before returning (on the calling thread).
    void flush() {
        std::vector<Line> lines;
        std::lock_guard out(gOutMutex);
        {
            std::lock_guard lock(mutex_);
            lines.swap(queue_);
        }
        for (const Line& l : lines) print(l);
        std::fflush(stdout);
    }

private:
    void loop() {
        std::vector<Line> lines;
        ThreadRegistrar registered = nullptr;
        for (;;) {
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this] { return quit_ || !queue_.empty() || (!registered_ && gRegistrar.load()); });
                if (queue_.empty() && quit_) break;
                lines.swap(queue_);
            }
            if (!registered)
                if ((registered = gRegistrar.load())) registered(), registered_ = true;
            {
                std::lock_guard out(gOutMutex);
                for (const Line& l : lines) print(l);
                std::fflush(stdout);
            }
            lines.clear();
        }
    }
    bool registered_ = false; // (the logging thread's)
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<Line> queue_;
    bool quit_ = false;
    std::atomic<bool> alive_{true};
    std::thread thread_;
};

Writer* writer() {
    static Writer w; // (gone at exit: later lines are printed directly)
    return w.alive() ? &w : nullptr;
}
} // namespace

void setHook(Hook hook, void* user) {
    std::lock_guard lock(gMutex);
    gHook = hook, gHookUser = user;
}

void write(Level level, std::string_view msg) {
    Line line{level, std::chrono::duration<double>(std::chrono::steady_clock::now() - gStart).count(), std::string(msg)};
    {
        std::lock_guard lock(gMutex);
        if (gHook) gHook(gHookUser, level, msg); // (synchronous: a caller collects one operation's lines)
    }
    Writer* w = writer();
    if (w && level < Level::Error) {
        w->push(std::move(line));
        return;
    }
    if (w) w->flush();
    std::lock_guard out(gOutMutex);
    print(line);
    std::fflush(stderr);
}

void setThreadRegistrar(ThreadRegistrar registrar) {
    gRegistrar = registrar;
    if (Writer* w = writer()) w->wake();
}

void flush() {
    if (Writer* w = writer()) w->flush();
}
} // namespace phx::log
