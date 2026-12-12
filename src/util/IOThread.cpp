#include "util/IOThread.hpp"

#include "util/Text.hpp"

#include "phx/kernel/ThreadManager.hpp"
#include "phx/profile/Profiler.hpp"

namespace ots {

IOThread::IOThread() : thread_([this] { loop(); }) {}

IOThread::~IOThread() {
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
    }
    cv_.notify_all();
    thread_.join();
}

void IOThread::post(const void* owner, JobPriority priority, std::function<void()> task) {
    {
        std::lock_guard lock(mutex_);
        queues_[std::min<std::size_t>(std::size_t(priority), kJobLevels - 1)].push_back({owner, std::move(task)});
    }
    cv_.notify_one();
}

void IOThread::write(std::filesystem::path file, std::string bytes, JobPriority priority) {
    post(nullptr, priority, [file = std::move(file), bytes = std::move(bytes)] { writeFileAtomic(file, bytes); });
}

void IOThread::cancel(const void* owner) {
    if (!owner) return;
    std::unique_lock lock(mutex_);
    for (auto& q : queues_) std::erase_if(q, [&](const Task& t) { return t.owner == owner; });
    idle_.wait(lock, [&] { return running_ != owner; });
}

void IOThread::flush() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return !busy_ && std::ranges::all_of(queues_, [](const auto& q) { return q.empty(); }); });
}

void IOThread::loop() {
    phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::IO, "io");
    std::unique_lock lock(mutex_);
    for (;;) {
        cv_.wait(lock, [&] { return quit_ || std::ranges::any_of(queues_, [](const auto& q) { return !q.empty(); }); });
        auto q = std::ranges::find_if(queues_, [](const auto& x) { return !x.empty(); });
        if (q == queues_.end()) break; // quitting, nothing left
        Task t = std::move(q->front());
        q->pop_front();
        running_ = t.owner, busy_ = true;
        lock.unlock();
        {
            PHX_PROFILE_SCOPE("IOThread::task");
            t.run();
        }
        t = {}; // (what it captured goes before the owner may)
        lock.lock();
        running_ = nullptr, busy_ = false;
        idle_.notify_all();
    }
}

IOThread& ioThread() {
    static IOThread io;
    return io;
}

} // namespace ots
